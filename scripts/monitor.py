"""Check Herald TLS/API, TURN reachability, storage and backup freshness."""

import argparse
import http.client
import json
import secrets
import shutil
import socket
import ssl
import struct
import time
from pathlib import Path


def check_backup(path):
    backups = list(path.glob('herald-*.db'))
    if not backups or time.time() - max(p.stat().st_mtime for p in backups) > 30 * 3600:
        raise RuntimeError('No verified backup in the last 30 hours')


def check_disk(path):
    if shutil.disk_usage(path).free < 5 * 1024**3:
        raise RuntimeError('Less than 5 GiB free disk space')


def check_https(config):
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


def check_turn(host):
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


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('config', type=Path)
    parser.add_argument('backups', type=Path)
    parser.add_argument('--https-only', action='store_true')
    args = parser.parse_args()
    config = json.loads(args.config.read_text(encoding='utf-8-sig'))
    check_https(config)
    if not args.https_only:
        check_turn(config['publicHost'])
        check_disk(args.backups)
        check_backup(args.backups)
    print('Herald health checks passed')
