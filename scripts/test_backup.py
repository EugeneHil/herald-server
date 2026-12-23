import sqlite3
import subprocess
import sys
import tempfile
import unittest
from contextlib import closing
from pathlib import Path


class BackupTest(unittest.TestCase):
    def test_live_wal_backup_can_be_restored(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'source.db'
            target = root / 'backups'
            with closing(sqlite3.connect(source)) as writer:
                writer.execute('PRAGMA journal_mode=WAL')
                writer.execute('CREATE TABLE messages (body TEXT)')
                writer.execute("INSERT INTO messages VALUES ('test')")
                writer.commit()
                subprocess.run([sys.executable, str(Path(__file__).with_name('backup.py')),
                                str(source), str(target)], check=True)
                backup, = target.glob('herald-*.db')
                with closing(sqlite3.connect(backup)) as restored:
                    self.assertEqual(restored.execute('SELECT body FROM messages').fetchall(), [('test',)])
                    self.assertEqual(restored.execute('PRAGMA integrity_check').fetchone(), ('ok',))

    def test_missing_source_does_not_create_backup(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            result = subprocess.run([sys.executable, str(Path(__file__).with_name('backup.py')),
                                     str(root / 'missing.db'), str(root / 'backups')],
                                    capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(list(root.rglob('*.db')))


if __name__ == '__main__':
    unittest.main()
