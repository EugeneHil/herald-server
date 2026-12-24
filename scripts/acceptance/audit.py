"""Exercise a packaged server using synthetic accounts and loopback TLS."""

import argparse
import base64
import hashlib
import http.client
import json
import os
import secrets
import socket
import sqlite3
import ssl
import struct
import subprocess
import time
import uuid
from datetime import datetime, timezone
from pathlib import Path

# Set by the CLI before any test instance is created.
ROOT = None
BINARY = None


def configure(binary, output):
    global ROOT, BINARY
    BINARY = Path(binary).resolve(strict=True)
    ROOT = Path(output).resolve()
    ROOT.mkdir(parents=True, exist_ok=True)


def now():
    return datetime.now(timezone.utc).isoformat()


class Client:
    def __init__(self, port, context, token):
        self.socket = context.wrap_socket(
            socket.create_connection(("127.0.0.1", port), timeout=10),
            server_hostname="127.0.0.1",
        )
        self.reader = self.socket.makefile("rb")
        key = base64.b64encode(os.urandom(16)).decode()
        self.socket.sendall(
            (
                f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nAuthorization: Bearer {token}\r\n\r\n"
            ).encode()
        )
        assert b" 101 " in self.reader.readline()
        headers = {}
        while (line := self.reader.readline()) != b"\r\n":
            assert line
            k, v = line.decode().split(":", 1)
            headers[k.lower()] = v.strip()
        assert (
            headers["sec-websocket-accept"]
            == base64.b64encode(
                hashlib.sha1(
                    (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()
                ).digest()
            ).decode()
        )

    def frame(self, opcode, data):
        mask = os.urandom(4)
        n = len(data)
        header = (
            bytes([0x80 | opcode, 0x80 | n])
            if n < 126
            else bytes([0x80 | opcode, 254]) + struct.pack("!H", n)
        )
        self.socket.sendall(
            header + mask + bytes(x ^ mask[i % 4] for i, x in enumerate(data))
        )

    def send(self, kind, body):
        self.frame(
            1,
            json.dumps(
                dict(
                    v=1,
                    type=kind,
                    id=uuid.uuid4().hex,
                    ts=int(time.time() * 1000),
                    body=body,
                )
            ).encode(),
        )

    def recv(self):
        while True:
            header = self.reader.read(2)
            if len(header) != 2:
                raise EOFError("WebSocket closed")
            first, second = header
            n = second & 127
            assert not second & 128
            if n == 126:
                n = struct.unpack("!H", self.reader.read(2))[0]
            if n == 127:
                n = struct.unpack("!Q", self.reader.read(8))[0]
            data = self.reader.read(n)
            assert len(data) == n
            opcode = first & 15
            if opcode == 9:
                self.frame(10, data)
                continue
            if opcode == 8:
                raise EOFError("WebSocket close frame")
            assert opcode == 1 and first & 128
            result = json.loads(data)
            assert result["type"] != "session.error", "Server rejected an envelope"
            return result

    def wait(self, kind):
        # Reconnects replay the sender's own messages before the storage ack.
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            frame = self.recv()
            if frame["type"] == kind:
                return frame["body"]
        raise RuntimeError(f"Missing {kind}")

    def drain(self):
        self.send("session.ping", {})
        frames = []
        while len(frames) < 100:
            frame = self.recv()
            if frame["type"] == "session.pong":
                return frames
            frames.append(frame)
        raise RuntimeError("No pong")

    def close(self):
        try:
            self.frame(8, struct.pack("!H", 1000))
        except OSError:
            pass
        self.reader.close()
        self.socket.close()


class TestServer:
    def __init__(self, name):
        self.root = ROOT / (name + "-" + uuid.uuid4().hex[:8])
        self.root.mkdir()
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        certs = self.root / "certs"
        subprocess.run(
            [str(BINARY), "cert", "generate", "--out", str(certs)],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        self.config = self.root / "config.json"
        self.db = self.root / "data" / "herald.db"
        self.config.write_text(
            json.dumps(
                dict(
                    bind="127.0.0.1",
                    port=self.port,
                    dataDir=str(self.db.parent),
                    certFile=str(certs / "server.crt"),
                    keyFile=str(certs / "server.key"),
                    turnSecret=secrets.token_hex(32),
                    publicHost="127.0.0.1",
                )
            )
        )
        self.command = [str(BINARY), "--config", str(self.config)]
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        self.context.check_hostname = False
        self.context.load_verify_locations(cafile=str(certs / "server.crt"))
        self.tokens = {}
        self.log = (self.root / "server.log").open("ab")
        self.process = None

    def request(self, method, path, status, body=None, token=None):
        with_connection = http.client.HTTPSConnection(
            "127.0.0.1", self.port, context=self.context, timeout=5
        )
        try:
            headers = {"Authorization": f"Bearer {token}"} if token else {}
            with_connection.request(method, path, body, headers)
            response = with_connection.getresponse()
            data = response.read()
            assert response.status == status, (path, response.status)
            return data
        finally:
            with_connection.close()

    def ready(self):
        t = time.monotonic()
        while True:
            try:
                self.request("GET", "/api/v1/users", 401)
                return time.monotonic() - t
            except OSError:
                if time.monotonic() - t > 30:
                    raise
                time.sleep(0.2)

    def start(self):
        self.process = subprocess.Popen(
            self.command + ["run"], stdout=self.log, stderr=self.log
        )
        return self.ready()

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.kill()
            self.process.wait(10)

    def register(self):
        import re

        for user in ["alice", "bob"]:
            invite = subprocess.check_output(
                self.command + ["invite", "create", "--user", user], text=True
            )
            code = re.search(r"&code=([^\s]+)", invite).group(1)
            self.tokens[user] = json.loads(
                self.request(
                    "POST",
                    "/api/v1/register",
                    201,
                    json.dumps(dict(code=code, username=user)),
                )
            )["token"]

    def client(self, user):
        return Client(self.port, self.context, self.tokens[user])

    def integrity(self, count):
        with sqlite3.connect(self.db) as db:
            assert db.execute("pragma integrity_check").fetchone() == ("ok",)
            assert db.execute("select count(*) from messages").fetchone() == (count,)
            assert db.execute(
                "select count(*) from receipts where delivered_upto=? and read_upto=?",
                (count, count),
            ).fetchone() == (1,)


def send(a, mid):
    a.send("msg.send", dict(id=mid, to="bob", text="synthetic acceptance " + mid))
    ack = a.wait("msg.stored")
    assert ack["id"] == mid
    return ack["seq"]


def receive_and_ack(a, b, ids, seq):
    frames = b.drain()
    messages = [f["body"]["message"] for f in frames if f["type"] == "msg.deliver"]
    assert [m["id"] for m in messages] == ids, "Unexpected delivery order"
    assert [m["seq"] for m in messages] == list(range(seq - len(ids) + 1, seq + 1))
    body = dict(conversation="alice\x1fbob", uptoSeq=seq)
    for kind in ["msg.ack-delivered", "msg.ack-read"]:
        b.send(kind, body)
        assert a.wait(kind) == body


def e2e():
    s = TestServer("e2e")
    try:
        s.start()
        s.register()
        a = s.client("alice")
        ids = [uuid.uuid4().hex for _ in range(2)]
        assert [send(a, i) for i in ids] == [1, 2]
        assert not any(f["type"].startswith("msg.ack-") for f in a.drain())
        b = s.client("bob")
        receive_and_ack(a, b, ids, 2)
        b.close()
        third = uuid.uuid4().hex
        assert send(a, third) == 3
        s.stop()
        a.close()
        elapsed = s.start()
        a = s.client("alice")
        a.drain()
        b = s.client("bob")
        receive_and_ack(a, b, [third], 3)
        assert send(a, third) == 3
        assert not any(f["type"] == "msg.deliver" for f in b.drain())
        b.close()
        b = s.client("bob")
        assert not any(f["type"] == "msg.deliver" for f in b.drain())
        b.close()
        a.close()
        s.integrity(3)
        sender = s.client("alice")
        for seq in range(4, 114):
            assert send(sender, uuid.uuid4().hex) == seq
        sender.close()
        sender = s.client("alice")
        assert send(sender, uuid.uuid4().hex) == 114
        sender.close()
        print(
            f"E2E PASS: offline 2, receipts, hard kill, restart {elapsed:.3f}s, backlog 1, duplicate retry and integrity",
            flush=True,
        )
    finally:
        s.stop()
        s.log.close()


def process_metrics(pid):
    command = f"Get-Process -Id {pid} | Select-Object PrivateMemorySize64,WorkingSet64,HandleCount | ConvertTo-Json -Compress"
    return json.loads(
        subprocess.check_output(
            ["powershell.exe", "-NoProfile", "-Command", command], text=True
        )
    )


def soak(hours, interval):
    s = TestServer("soak")
    started = time.monotonic()
    samples = []
    count = 0
    run_log = ROOT / "soak-samples.jsonl"
    final = ROOT / "soak-result.json"
    if run_log.exists() or final.exists():
        s.log.close()
        raise FileExistsError("Use a new output directory for each soak")
    result = dict(started=now(), hours=hours, root=str(s.root), status="FAILED")
    try:
        s.start()
        s.register()
        while True:
            a = s.client("alice")
            mid = uuid.uuid4().hex
            count += 1
            assert send(a, mid) == count
            b = s.client("bob")
            receive_and_ack(a, b, [mid], count)
            a.close()
            b.close()
            s.integrity(count)
            s.request("GET", "/api/v1/users", 200, token=s.tokens["alice"])
            m = process_metrics(s.process.pid)
            m.update(
                timestamp=now(),
                elapsed_seconds=round(time.monotonic() - started, 2),
                messages=count,
                sqlite_bytes=sum(
                    p.stat().st_size for p in s.db.parent.glob("herald.db*")
                ),
            )
            samples.append(m)
            with run_log.open("a") as f:
                f.write(json.dumps(m) + "\n")
            if time.monotonic() - started >= hours * 3600:
                break
            time.sleep(
                min(interval, max(0, hours * 3600 - (time.monotonic() - started)))
            )
        assert len(samples) >= max(1, int(hours * 3600 / (interval + 2)) - 2), (
            "Too few samples for requested duration"
        )
        assert (
            max(m["PrivateMemorySize64"] for m in samples)
            < samples[0]["PrivateMemorySize64"] + 32 * 1024**2
        ), "Private memory growth exceeded 32 MiB"
        assert (
            max(m["HandleCount"] for m in samples) <= samples[0]["HandleCount"] + 32
        ), "Handle growth exceeded 32"
        assert max(m["sqlite_bytes"] for m in samples) < 128 * 1024**2, (
            "SQLite footprint exceeded 128 MiB"
        )
        result["status"] = "PASS"
    except BaseException as ex:
        result["error"] = repr(ex)
        raise
    finally:
        s.stop()
        s.log.close()
        result.update(
            ended=now(),
            elapsed_seconds=round(time.monotonic() - started, 2),
            samples=len(samples),
            messages=count,
        )
        if samples:
            result["resources"] = {
                k: dict(
                    first=samples[0][k],
                    last=samples[-1][k],
                    minimum=min(m[k] for m in samples),
                    maximum=max(m[k] for m in samples),
                )
                for k in [
                    "PrivateMemorySize64",
                    "WorkingSet64",
                    "HandleCount",
                    "sqlite_bytes",
                ]
            }
        final.write_text(json.dumps(result, indent=2))
        print(json.dumps(result), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["e2e", "soak"])
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--hours", type=float, default=48)
    parser.add_argument("--interval", type=float, default=60)
    args = parser.parse_args()
    if args.hours <= 0 or args.interval <= 0:
        parser.error("Hours and interval must be positive")
    configure(args.binary, args.output)
    if args.mode == "e2e":
        e2e()
    else:
        soak(args.hours, args.interval)
