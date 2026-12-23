"""Create and verify an online SQLite backup without stopping the server."""

import argparse
import hashlib
import re
import shutil
import sqlite3
import tempfile
from contextlib import closing
from datetime import datetime, timezone
from pathlib import Path
from time import monotonic, sleep


def backup(source: Path, destination: Path) -> Path:
    source = source.resolve(strict=True)
    destination.mkdir(parents=True, exist_ok=True)
    deadline = monotonic() + 120

    def progress(status, remaining, total):
        if monotonic() > deadline:
            raise TimeoutError('SQLite backup exceeded 120 seconds')

    with tempfile.TemporaryDirectory(dir=destination) as directory:
        temporary = Path(directory) / 'snapshot.db'
        with closing(sqlite3.connect(source.as_uri() + '?mode=ro', uri=True)) as live:
            with closing(sqlite3.connect(temporary)) as snapshot:
                live.backup(snapshot, pages=128, progress=progress)
                snapshot.execute('PRAGMA journal_mode=DELETE')
                if snapshot.execute('PRAGMA integrity_check').fetchall() != [('ok',)]:
                    raise RuntimeError('Backup integrity check failed')
        # Reopen the backup as a standalone database before publishing it.
        with closing(sqlite3.connect(temporary.as_uri() + '?mode=ro', uri=True)) as restored:
            if restored.execute('PRAGMA integrity_check').fetchall() != [('ok',)]:
                raise RuntimeError('Restored database integrity check failed')
        timestamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
        result = destination / f'herald-{timestamp}.db'
        temporary.rename(result)
    return result


def copy_verified_files(database: Path, source: Path, destination: Path):
    destination.mkdir()
    with closing(sqlite3.connect(database.as_uri() + '?mode=ro', uri=True)) as db:
        if db.execute('PRAGMA integrity_check').fetchall() != [('ok',)]:
            raise RuntimeError('Database integrity check failed')
        for file_id, size, digest in db.execute('SELECT id, size, sha256 FROM files'):
            if not isinstance(file_id, str) or not re.fullmatch('[0-9a-f]{32}', file_id):
                raise RuntimeError('Invalid file ID in backup database')
            original = source / file_id
            copied = destination / file_id
            if original.is_symlink():
                raise RuntimeError('Unexpected symbolic link in file storage')
            checksum = hashlib.sha256()
            total = 0
            with original.open('rb') as reader, copied.open('xb') as writer:
                while chunk := reader.read(1024 * 1024):
                    writer.write(chunk)
                    checksum.update(chunk)
                    total += len(chunk)
            if total != size or checksum.hexdigest() != digest:
                raise RuntimeError('Uploaded file failed size or digest verification')


def backup_full(source: Path, destination: Path) -> Path:
    """Publish a database and its committed uploads as one verified bundle."""
    source = source.resolve(strict=True)
    destination = destination.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    for attempt in range(2):
        with tempfile.TemporaryDirectory(dir=destination) as directory:
            stage = Path(directory) / 'bundle'
            stage.mkdir()
            snapshot = backup(source, stage)
            database = stage / 'herald.db'
            snapshot.rename(database)
            try:
                copy_verified_files(database, source.parent / 'files', stage / 'files')
            except FileNotFoundError:
                # TTL cleanup removes file bytes just before deleting the row.
                # A fresh snapshot can exclude an upload expired during this copy.
                if attempt:
                    raise
            else:
                result = destination / snapshot.stem
                stage.rename(result)
                return result
        sleep(1)


def restore_full(bundle: Path, destination: Path) -> Path:
    """Restore into a new data directory and relocate stored file paths."""
    bundle = bundle.resolve(strict=True)
    destination = destination.resolve()
    if destination.exists():
        raise FileExistsError(destination)
    with tempfile.TemporaryDirectory(dir=destination.parent) as directory:
        stage = Path(directory) / 'data'
        stage.mkdir()
        database = stage / 'herald.db'
        shutil.copyfile(bundle / 'herald.db', database)
        copy_verified_files(database, bundle / 'files', stage / 'files')
        with closing(sqlite3.connect(database)) as db:
            for file_id, in db.execute('SELECT id FROM files').fetchall():
                db.execute('UPDATE files SET path = ? WHERE id = ?',
                           (str(destination / 'files' / file_id), file_id))
            db.commit()
        stage.rename(destination)
    return destination


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--include-files', action='store_true')
    mode.add_argument('--restore', action='store_true')
    args = parser.parse_args()
    operation = restore_full if args.restore else backup_full if args.include_files else backup
    print(operation(args.source, args.destination))
