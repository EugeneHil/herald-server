"""Check Herald TLS/API, TURN reachability, storage and backup freshness."""

import argparse
import http.client
import json
import secrets
import shutil
import socket
import ssl
import struct
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path


def check_backup(path, require_files=False):
    backups = [p for p in path.glob('herald-*')
               if p.is_dir() and (p / 'herald.db').is_file() and (p / 'files').is_dir()]
    if not require_files:
        backups.extend(path.glob('herald-*.db'))
    age = time.time() - max((p.stat().st_mtime for p in backups), default=0)
    if age > 30 * 3600:
        raise RuntimeError('No verified backup in the last 30 hours')
    return age


def check_disk(path):
    free = shutil.disk_usage(path).free
    if free < 5 * 1024**3:
        raise RuntimeError('Less than 5 GiB free disk space')
    return free


def check_https(config):
    start = time.monotonic()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.load_verify_locations(cafile=config['certFile'])
    connection = http.client.HTTPSConnection('127.0.0.1', config['port'], context=context, timeout=5)
    try:
        connection.request('GET', '/api/v1/users')
        response = connection.getresponse()
        if response.status != 401:
            raise RuntimeError(f'HTTPS probe returned {response.status}, expected 401')
    finally:
        connection.close()
    return round((time.monotonic() - start) * 1000, 2)


def check_turn(host):
    start = time.monotonic()
    with socket.create_connection((host, 3478), timeout=5):
        pass
    transaction = secrets.token_bytes(12)
    header = struct.pack('!HHI12s', 1, 0, 0x2112A442, transaction)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.settimeout(5)
        probe.connect((host, 3478))
        probe.send(header)
        reply = probe.recv(4096)
    if len(reply) < 20 or reply[:2] != b'\x01\x01' or reply[4:20] != header[4:20]:
        raise RuntimeError('TURN STUN binding probe returned an invalid response')
    return round((time.monotonic() - start) * 1000, 2)


def run_checks(checks, output=None):
    results = {}
    for name, check in checks.items():
        try:
            results[name] = {'ok': True, 'value': check()}
        except Exception as error:
            results[name] = {'ok': False, 'error': type(error).__name__}
    failed = [name for name, result in results.items() if not result['ok']]
    if output is not None:
        metrics = {'timestamp': datetime.now(timezone.utc).isoformat(),
                   'healthy': not failed, 'checks': results}
        with tempfile.TemporaryDirectory(dir=output.parent) as directory:
            staged = Path(directory) / 'metrics.json'
            staged.write_text(json.dumps(metrics, indent=2), encoding='utf-8')
            staged.replace(output)
    if failed:
        raise RuntimeError('Failed health checks: ' + ', '.join(failed))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('config', type=Path)
    parser.add_argument('backups', type=Path)
    parser.add_argument('--https-only', action='store_true')
    parser.add_argument('--require-files', action='store_true')
    parser.add_argument('--metrics', type=Path)
    args = parser.parse_args()
    config = json.loads(args.config.read_text(encoding='utf-8-sig'))
    checks = {'https_ms': lambda: check_https(config)}
    if not args.https_only:
        checks.update({'turn_ms': lambda: check_turn(config['publicHost']),
                       'disk_free_bytes': lambda: check_disk(args.backups),
                       'backup_age_seconds': lambda: check_backup(args.backups, args.require_files)})
    run_checks(checks, args.metrics)
    print('Herald health checks passed')
