"""Poll the public Herald release feed and apply a verified, newer package locally."""

import argparse
import hashlib
import json
import os
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import zipfile
from contextlib import closing
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen

REPOSITORY = 'EugeneHil/herald-server'
ASSET_NAME = 'herald-windows.zip'
MAX_PACKAGE_BYTES = 512 * 1024**2


def version(tag):
    if not isinstance(tag, str) or not re.fullmatch(r'v\d+\.\d+\.\d+', tag):
        raise RuntimeError('Invalid release version')
    return tuple(map(int, tag[1:].split('.')))


def get_latest_release():
    url = f'https://api.github.com/repos/{REPOSITORY}/releases/latest'
    request = Request(url, headers={'Accept': 'application/vnd.github+json', 'User-Agent': 'Herald-VPS'})
    try:
        with urlopen(request, timeout=30) as response:
            return json.load(response)
    except HTTPError as error:
        if error.code == 404:
            return None
        raise


def select_release(release, installed):
    if not release or release['draft'] or release['prerelease']:
        return None
    tag = release['tag_name']
    if version(tag) <= version(installed):
        return None
    assets = [asset for asset in release['assets'] if asset['name'] == ASSET_NAME and asset['state'] == 'uploaded']
    if not assets:
        return None
    asset, = assets
    expected_url = f'https://github.com/{REPOSITORY}/releases/download/{tag}/{ASSET_NAME}'
    if (asset['browser_download_url'] != expected_url or
            not re.fullmatch(r'sha256:[0-9a-f]{64}', asset['digest'] or '') or
            not 0 < asset['size'] <= MAX_PACKAGE_BYTES):
        raise RuntimeError('Invalid release asset metadata')
    return asset


def fetch_package(asset, root):
    stage = Path(tempfile.mkdtemp(dir=root))
    archive = stage / ASSET_NAME
    digest = hashlib.sha256()
    count = 0
    request = Request(asset['browser_download_url'], headers={'User-Agent': 'Herald-VPS'})
    with urlopen(request, timeout=30) as response, archive.open('xb') as output:
        while chunk := response.read(1024 * 1024):
            count += len(chunk)
            if count > asset['size']:
                raise RuntimeError('Release asset exceeds expected size')
            digest.update(chunk)
            output.write(chunk)
    if count != asset['size'] or 'sha256:' + digest.hexdigest() != asset['digest']:
        raise RuntimeError('Release asset size or SHA-256 mismatch')
    extracted = stage / 'Release'
    extracted.mkdir()
    with zipfile.ZipFile(archive) as package:
        names = set()
        total = 0
        for entry in package.infolist():
            name = entry.filename.lower()
            total += entry.file_size
            if (name in names or total > MAX_PACKAGE_BYTES or
                    (name != 'herald-server.exe' and
                     not re.fullmatch(r'[a-z0-9][a-z0-9_.-]*\.dll', name)) or
                    re.fullmatch(r'(con|prn|aux|nul|com[0-9]|lpt[0-9])\..*', name)):
                raise RuntimeError('Unexpected entry in release archive')
            names.add(name)
            with package.open(entry) as source, (extracted / entry.filename).open('xb') as output:
                shutil.copyfileobj(source, output)
        if 'herald-server.exe' not in names:
            raise RuntimeError('Release archive has no server executable')
    return extracted


def schema_version(database):
    with closing(sqlite3.connect(database.as_uri() + '?mode=ro', uri=True)) as db:
        return db.execute('SELECT MAX(version) FROM schema_version').fetchone()[0]


def verify_schema(package, root):
    config = json.loads((root / 'config.json').read_text(encoding='utf-8-sig'))
    database = Path(config['dataDir']).resolve() / 'herald.db'
    with tempfile.TemporaryDirectory(dir=root / 'ops') as directory:
        isolated = Path(directory)
        snapshot = subprocess.check_output([sys.executable, '-I', '-B',
            str(root / 'ops' / 'backup.py'), str(database), str(isolated)], text=True).strip()
        copy = isolated / 'herald.db'
        Path(snapshot).rename(copy)
        before = schema_version(copy)
        test_config = isolated / 'config.json'
        test_config.write_text(json.dumps({'dataDir': str(isolated)}), encoding='utf-8')
        environment = {key: value for key, value in os.environ.items()
                       if not key.upper().startswith('HERALD_')}
        subprocess.run([str(package / 'herald-server.exe'), '--config', str(test_config),
                        'user', 'list'], env=environment, check=True, stdout=subprocess.DEVNULL, timeout=30)
        if schema_version(copy) != before:
            raise RuntimeError('Release changes the database schema; review recovery before deployment')


def apply_package(package, root):
    verify_schema(package, root)
    subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-File',
                    str(root / 'ops' / 'update-server.ps1'), '-ReleaseDirectory', str(package),
                    '-Python', sys.executable, '-ConfigPath', str(root / 'config.json'),
                    '-BackupDirectory', str(root / 'backups'), '-ReleasesDirectory', str(root / 'releases')],
                   check=True)


def save_state(path, state):
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        temporary = Path(directory) / 'state.json'
        temporary.write_text(json.dumps(state), encoding='utf-8')
        temporary.replace(path)


def poll(state_path, root, check_only=False):
    state = json.loads(state_path.read_text(encoding='utf-8-sig'))
    version(state['installed'])
    release = get_latest_release()
    asset = select_release(release, state['installed'])
    if asset is None:
        print('No newer stable release package available')
        return
    tag = release['tag_name']
    attempted = state.get('attempted')
    if attempted and version(tag) <= version(attempted):
        raise RuntimeError('Release deployment failed or was interrupted; review before retrying')
    if check_only:
        print(f'New stable release available: {tag}')
        return
    with tempfile.TemporaryDirectory(dir=state_path.parent) as directory:
        package = fetch_package(asset, Path(directory))
        save_state(state_path, {'installed': state['installed'], 'attempted': tag})
        apply_package(package, root)
        save_state(state_path, {'installed': tag})
    print(f'Deployed {tag}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('state', type=Path)
    parser.add_argument('--root', type=Path, default=Path(r'C:\herald'))
    parser.add_argument('--check-only', action='store_true')
    args = parser.parse_args()
    poll(args.state.resolve(strict=True), args.root.resolve(strict=True), args.check_only)
