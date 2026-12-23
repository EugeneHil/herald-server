"""Exercise the packaged server against an isolated loopback database."""

import argparse
import base64
import concurrent.futures
import hashlib
import hmac
import http.client
import json
import re
import secrets
import socket
import ssl
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def run(binary: Path, requests: int):
    with tempfile.TemporaryDirectory(prefix='herald-smoke-') as name:
        root = Path(name)
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
        secret = secrets.token_hex(32)
        config = root / 'config.json'
        certs = root / 'certs'
        subprocess.run([str(binary), 'cert', 'generate', '--out', str(certs)],
                       check=True, stdout=subprocess.DEVNULL)
        config.write_text(json.dumps({
            'bind': '127.0.0.1', 'port': port, 'dataDir': str(root / 'data'),
            'certFile': str(certs / 'server.crt'), 'keyFile': str(certs / 'server.key'),
            'turnSecret': secret, 'publicHost': '127.0.0.1',
            'limits': {'userQuotaBytes': 2 * 1024 * 1024},
        }))
        command = [str(binary), '--config', str(config)]
        invites = {}
        for user in ('smoke-alice', 'smoke-bob'):
            output = subprocess.check_output(command + ['invite', 'create', '--user', user], text=True)
            invites[user] = re.search(r'&code=([^\s]+)', output).group(1)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        # The certificate was created specifically for this temporary server.
        context.check_hostname = False
        context.load_verify_locations(cafile=str(certs / 'server.crt'))

        def request(method, path, status, body=None, token=None):
            connection = http.client.HTTPSConnection('127.0.0.1', port, context=context, timeout=5)
            try:
                headers = {'Authorization': f'Bearer {token}'} if token else {}
                connection.request(method, path, body, headers)
                response = connection.getresponse()
                data = response.read()
                if response.status != status:
                    raise RuntimeError(f'{method} {path}: expected {status}, got {response.status}')
                return data
            finally:
                connection.close()

        def wait_until_ready(process):
            deadline = time.monotonic() + 10
            while True:
                try:
                    request('GET', '/api/v1/users', 401)
                    return
                except OSError:
                    if process.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError('Test server did not start')
                    time.sleep(0.1)

        with (root / 'server.log').open('w') as log:
            process = subprocess.Popen(command + ['run'], stdout=log, stderr=log)
            try:
                wait_until_ready(process)
                tokens = {}
                for user, code in invites.items():
                    payload = json.dumps({'code': code, 'username': user})
                    response = json.loads(request('POST', '/api/v1/register', 201, payload))
                    tokens[user] = response['token']
                    request('POST', '/api/v1/register', 403, payload)
                alice = tokens['smoke-alice']
                users = json.loads(request('GET', '/api/v1/users?prefix=smoke-b', 200, token=alice))
                assert users['users'] == ['smoke-bob']
                turn = json.loads(request('GET', '/api/v1/turn', 200, token=alice))
                digest = hmac.digest(secret.encode(), turn['username'].encode(), 'sha1')
                assert turn['credential'] == base64.b64encode(digest).decode()
                payload = secrets.token_bytes(1024 * 1024)
                file = json.loads(request('PUT', '/api/v1/files', 201, payload, alice))
                assert file['sha256'] == hashlib.sha256(payload).hexdigest()
                assert request('GET', '/api/v1/files/' + file['fileId'], 200, token=alice) == payload
                # Both uploads pass the header check while only 1 MiB is stored.
                # They must not both commit another 768 KiB against a 2 MiB quota.
                chunk = b'x' * (768 * 1024)
                pending = []
                try:
                    for _ in range(2):
                        peer = http.client.HTTPSConnection('127.0.0.1', port, context=context, timeout=5)
                        pending.append(peer)
                        peer.putrequest('PUT', '/api/v1/files')
                        peer.putheader('Authorization', f'Bearer {alice}')
                        peer.putheader('Content-Length', str(len(chunk)))
                        peer.endheaders()
                        peer.send(chunk[:1])
                    deadline = time.monotonic() + 5
                    while len(list((root / 'data' / 'files').iterdir())) < 3:
                        if time.monotonic() > deadline:
                            raise RuntimeError('Both concurrent uploads did not start')
                        time.sleep(0.01)
                    statuses = []
                    for peer in pending:
                        peer.send(chunk[1:])
                        response = peer.getresponse()
                        statuses.append(response.status)
                        response.read()
                    assert statuses == [201, 507], f'Concurrent upload statuses: {statuses}'
                    assert len(list((root / 'data' / 'files').iterdir())) == 2
                finally:
                    for peer in pending:
                        peer.close()
                print('HTTPS registration, replay rejection, auth, user search, TURN, file roundtrip and concurrent quota passed')
                if requests:
                    def probe(_):
                        start = time.monotonic()
                        request('GET', '/api/v1/users', 200, token=alice)
                        return (time.monotonic() - start) * 1000

                    start = time.monotonic()
                    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
                        samples = sorted(pool.map(probe, range(requests)))
                    print(f'{requests} requests, 16 workers, {requests / (time.monotonic() - start):.1f} req/s, '
                          f'p50 {statistics.median(samples):.1f} ms, p95 {samples[int(0.95 * (requests - 1))]:.1f} ms')
                backup_script = Path(__file__).with_name('backup.py')
                bundle = subprocess.check_output([sys.executable, '-I', '-B', str(backup_script),
                                                  str(root / 'data' / 'herald.db'), str(root / 'backups'),
                                                  '--include-files'], text=True).strip()
                restored = root / 'restored'
                subprocess.run([sys.executable, '-I', '-B', str(backup_script), bundle,
                                str(restored), '--restore'], check=True, stdout=subprocess.DEVNULL)
            finally:
                process.terminate()
                process.wait(timeout=10)

        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
        settings = json.loads(config.read_text())
        settings.update({'dataDir': str(restored), 'port': port})
        config.write_text(json.dumps(settings))
        with (root / 'restore.log').open('w') as log:
            process = subprocess.Popen(command + ['run'], stdout=log, stderr=log)
            try:
                wait_until_ready(process)
                assert request('GET', '/api/v1/files/' + file['fileId'], 200, token=alice) == payload
                print('Online full backup restored: authenticated file download passed')
            finally:
                process.terminate()
                process.wait(timeout=10)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--requests', type=int, default=0)
    args = parser.parse_args()
    run(args.binary.resolve(strict=True), args.requests)
