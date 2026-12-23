"""Check isolated NSSM/SCM crash recovery and TCP-only TURN relay."""

import argparse
import base64
import hmac
import re
import secrets
import socket
import subprocess
import time
from pathlib import Path

import audit
from audit import TestServer, receive_and_ack, send

NSSM = None
TURN = None
UCLIENT = None


def call(*args):
    subprocess.run(
        args, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )


def ps(command):
    return subprocess.check_output(
        ["powershell.exe", "-NoProfile", "-Command", command], text=True
    ).strip()


def install(name, exe, arguments, log):
    if (
        subprocess.run(
            ["sc.exe", "query", name],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        ).returncode
        == 0
    ):
        raise RuntimeError(f"Test service already exists: {name}")
    call(NSSM, "install", name, exe)
    try:
        for key, value in [
            ("AppDirectory", str(Path(log).parent)),
            ("AppParameters", arguments),
            ("Start", "SERVICE_DEMAND_START"),
            ("AppStdout", str(log)),
            ("AppStderr", str(log)),
        ]:
            call(NSSM, "set", name, key, value)
        call(NSSM, "set", name, "AppExit", "Default", "Suicide")
        call(NSSM, "set", name, "AppExit", "0", "Exit")
        call(
            "sc.exe",
            "failure",
            name,
            "reset=",
            "86400",
            "actions=",
            "restart/5000/restart/30000/restart/60000",
        )
        call("sc.exe", "start", name)
    except:
        remove(name)
        raise


def remove(name):
    subprocess.run(["sc.exe", "stop", name], stdout=subprocess.DEVNULL)
    try:
        ps(
            f"(Get-Service '{name}').WaitForStatus('Stopped',[TimeSpan]::FromSeconds(15))"
        )
    finally:
        call(NSSM, "remove", name, "confirm")


def child(name, exe):
    result = ps(
        f"$s=Get-CimInstance Win32_Service -Filter \"Name='{name}'\"; if($s.State -eq 'Running') {{ Get-CimInstance Win32_Process -Filter ('ParentProcessId='+$s.ProcessId) | Where-Object {{$_.ExecutablePath -eq '{exe}'}} | Select-Object -ExpandProperty ProcessId }}"
    )
    return int(result) if result else None


def wait_child(name, exe, old=None):
    until = time.monotonic() + 45
    while time.monotonic() < until:
        p = child(name, exe)
        if p and p != old:
            return p
        time.sleep(0.5)
    raise RuntimeError(f"{name} child did not recover")


def kill(pid):
    call("taskkill.exe", "/PID", str(pid), "/F")


def server_probe():
    s = TestServer("service")
    name = "HeraldAcceptanceServer"
    installed = False
    try:
        install(
            name,
            str(s.command[0]),
            f'--config "{s.config}" run',
            s.root / "service.log",
        )
        installed = True
        old = wait_child(name, str(s.command[0]))
        s.ready()
        s.register()
        a = s.client("alice")
        mid = secrets.token_hex(16)
        assert send(a, mid) == 1
        start = time.monotonic()
        kill(old)
        new = wait_child(name, str(s.command[0]), old)
        s.ready()
        elapsed = time.monotonic() - start
        a.close()
        a = s.client("alice")
        a.drain()
        b = s.client("bob")
        receive_and_ack(a, b, [mid], 1)
        a.close()
        b.close()
        s.integrity(1)
        print(
            f"SERVER SCM CRASH RECOVERY PASS: child {old} -> {new}, {elapsed:.2f}s, pending message recovered and SQLite integrity OK",
            flush=True,
        )
    finally:
        if installed:
            remove(name)
        s.log.close()


def turn_probe():
    name = "HeraldAcceptanceTurn"
    root = audit.ROOT / ("turn-tcp-" + secrets.token_hex(4))
    root.mkdir(exist_ok=True)
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    secret = secrets.token_hex(32)
    config = root / "turnserver.conf"
    config.write_text(
        "\n".join(
            [
                f"listening-port={port}",
                "listening-ip=127.0.0.1",
                "relay-ip=127.0.0.1",
                "min-port=49300",
                "max-port=49339",
                "realm=herald-acceptance",
                "fingerprint",
                "no-tls",
                "no-dtls",
                "no-udp",
                "no-cli",
                "allow-loopback-peers",
                "no-multicast-peers",
                "use-auth-secret",
                f"static-auth-secret={secret}",
                f"log-file={root / 'turn.log'}",
                "simple-log",
            ]
        )
    )

    def relay():
        username = str(int(time.time()) + 600) + ":acceptance"
        password = base64.b64encode(
            hmac.digest(secret.encode(), username.encode(), "sha1")
        ).decode()
        args = [
            UCLIENT,
            "-t",
            "-y",
            "-c",
            "-n",
            "40",
            "-p",
            str(port),
            "-u",
            username,
            "-w",
            password,
            "127.0.0.1",
        ]
        run = subprocess.run(
            args,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=45,
        )
        output = run.stdout
        assert run.returncode == 0, "TURN relay client failed"
        summary = [
            line
            for line in output.splitlines()
            if "tot_send_msgs" in line
            or "total lost packets" in line
            or "total send bytes" in line
        ]
        (root / "relay-summary.log").open("a").write("\n".join(summary) + "\n")
        assert re.search(r"tot_send_msgs=80, tot_recv_msgs=80", output) and re.search(
            r"total lost packets\s+0", output, re.I
        ), "\n".join(summary)
        print("\n".join(summary), flush=True)

    def udp_unavailable():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.settimeout(1)
            packet = bytes.fromhex("000100002112a442") + secrets.token_bytes(12)
            probe.sendto(packet, ("127.0.0.1", port))
            try:
                probe.recv(4096)
            except (TimeoutError, ConnectionResetError):
                return
            raise AssertionError("UDP answered on TCP-only instance")

    installed = False
    try:
        install(name, TURN, "-c turnserver.conf", root / "service-verified.log")
        installed = True
        old = wait_child(name, TURN)
        time.sleep(2)
        udp_unavailable()
        relay()
        start = time.monotonic()
        kill(old)
        new = wait_child(name, TURN, old)
        time.sleep(2)
        udp_unavailable()
        relay()
        print(
            f"TURN TCP-ONLY AND SCM CRASH RECOVERY PASS: child {old} -> {new}, {time.monotonic() - start:.2f}s including relay validation",
            flush=True,
        )
    finally:
        if installed:
            remove(name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--nssm", type=Path, required=True)
    parser.add_argument("--turn-directory", type=Path, required=True)
    args = parser.parse_args()
    audit.configure(args.binary, args.output)
    NSSM = str(args.nssm.resolve(strict=True))
    TURN = str((args.turn_directory / "turnserver.exe").resolve(strict=True))
    UCLIENT = str((args.turn_directory / "turnutils_uclient.exe").resolve(strict=True))
    server_probe()
    turn_probe()
