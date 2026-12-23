"""Create and verify an online SQLite backup without stopping the server."""

import argparse
import sqlite3
import tempfile
from contextlib import closing
from datetime import datetime, timezone
from pathlib import Path
from time import monotonic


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


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    print(backup(args.source, args.destination))
