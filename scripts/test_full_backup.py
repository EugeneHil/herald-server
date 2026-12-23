import hashlib
import sqlite3
import tempfile
import unittest
from contextlib import closing
from pathlib import Path
from unittest.mock import patch

from backup import backup_full, copy_verified_files, restore_full


class FullBackupTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.data = self.root / 'data'
        self.files = self.data / 'files'
        self.files.mkdir(parents=True)
        self.database = self.data / 'herald.db'
        self.id = 'a' * 32
        self.payload = b'completed upload'
        self.blob = self.files / self.id
        self.blob.write_bytes(self.payload)
        with closing(sqlite3.connect(self.database)) as db:
            db.execute('CREATE TABLE files (id TEXT, size INTEGER, sha256 TEXT, path TEXT)')
            db.execute('INSERT INTO files VALUES (?, ?, ?, ?)',
                       (self.id, len(self.payload), hashlib.sha256(self.payload).hexdigest(), str(self.blob)))
            db.commit()
        self.backups = self.root / 'backups'

    def test_backup_and_restore_relocate_file_paths(self):
        (self.files / ('b' * 32)).write_bytes(b'uncommitted upload')
        bundle = backup_full(self.database, self.backups)
        self.assertEqual(list((bundle / 'files').iterdir()), [bundle / 'files' / self.id])
        destination = self.root / 'restored'
        restore_full(bundle, destination)
        self.assertEqual((destination / 'files' / self.id).read_bytes(), self.payload)
        with closing(sqlite3.connect(destination / 'herald.db')) as db:
            self.assertEqual(db.execute('SELECT path FROM files').fetchone()[0],
                             str(destination.resolve() / 'files' / self.id))
            self.assertEqual(db.execute('PRAGMA integrity_check').fetchone(), ('ok',))
        with self.assertRaises(FileExistsError):
            restore_full(bundle, destination)

    def test_corruption_or_missing_blob_prevents_publication(self):
        self.blob.write_bytes(b'wrong')
        with self.assertRaises(RuntimeError):
            backup_full(self.database, self.backups)
        self.assertFalse(list(self.backups.iterdir()))
        self.blob.unlink()
        with self.assertRaises(FileNotFoundError):
            backup_full(self.database, self.backups)
        self.assertFalse(list(self.backups.iterdir()))

    def test_corrupted_bundle_cannot_be_restored(self):
        bundle = backup_full(self.database, self.backups)
        (bundle / 'files' / self.id).write_bytes(b'wrong')
        destination = self.root / 'restored'
        with self.assertRaises(RuntimeError):
            restore_full(bundle, destination)
        self.assertFalse(destination.exists())

    def test_malformed_file_id_refuses_to_copy_outside_data(self):
        with closing(sqlite3.connect(self.database)) as db:
            db.execute("UPDATE files SET id = '../other'")
            db.commit()
        with self.assertRaises(RuntimeError):
            backup_full(self.database, self.backups)
        self.assertFalse(list(self.backups.iterdir()))

    def test_expiry_during_copy_retries_a_fresh_snapshot(self):
        attempts = 0

        def copy_after_expiry(database, source, destination):
            nonlocal attempts
            attempts += 1
            if attempts == 1:
                self.blob.unlink()
                with closing(sqlite3.connect(self.database)) as db:
                    db.execute('DELETE FROM files')
                    db.commit()
            copy_verified_files(database, source, destination)

        with patch('backup.copy_verified_files', side_effect=copy_after_expiry):
            bundle = backup_full(self.database, self.backups)
        self.assertEqual(attempts, 2)
        self.assertEqual(list((bundle / 'files').iterdir()), [])
        self.assertEqual(list(self.backups.resolve().iterdir()), [bundle])


if __name__ == '__main__':
    unittest.main()
