import hashlib
import io
import json
import sqlite3
import tempfile
import unittest
import zipfile
from contextlib import closing
from pathlib import Path
from unittest.mock import patch

from release_update import fetch_package, poll, select_release, verify_schema


def release(tag='v0.2.0', content=b'package'):
    return {'tag_name': tag, 'draft': False, 'prerelease': False, 'assets': [{
        'name': 'herald-windows.zip', 'state': 'uploaded', 'size': len(content),
        'digest': 'sha256:' + hashlib.sha256(content).hexdigest(),
        'browser_download_url': 'https://github.com/EugeneHil/herald-server/releases/download/'
                                + tag + '/herald-windows.zip'}]}


def archive(entries):
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, 'w') as package:
        for name, value in entries.items():
            package.writestr(name, value)
    return buffer.getvalue()


class ReleaseUpdateTest(unittest.TestCase):
    def test_select_only_newer_stable_release_from_expected_location(self):
        self.assertIsNone(select_release(release(), 'v0.2.0'))
        self.assertIsNone(select_release(release(), 'v0.10.0'))
        self.assertEqual(select_release(release('v0.10.0'), 'v0.2.0')['name'], 'herald-windows.zip')
        self.assertIsNone(select_release(dict(release(), prerelease=True), 'v0.1.0'))
        invalid = release()
        invalid['assets'][0]['browser_download_url'] = 'https://untrusted.example/package.zip'
        with self.assertRaises(RuntimeError):
            select_release(invalid, 'v0.1.0')

    def test_download_verifies_digest_and_rejects_archive_traversal(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for entries in ({'herald-server.exe': b'exe', 'dependency.dll': b'dll'},
                            {'herald-server.exe': b'exe', '../escape.dll': b'bad'}):
                content = archive(entries)
                asset = release(content=content)['assets'][0]
                with patch('release_update.urlopen', return_value=io.BytesIO(content)):
                    if '../escape.dll' in entries:
                        with self.assertRaises(RuntimeError):
                            fetch_package(asset, root)
                    else:
                        result = fetch_package(asset, root)
                        self.assertEqual((result / 'herald-server.exe').read_bytes(), b'exe')
            asset = release(content=b'expected')['assets'][0]
            with patch('release_update.urlopen', return_value=io.BytesIO(b'corrupt!')):
                with self.assertRaises(RuntimeError):
                    fetch_package(asset, root)

    def test_failed_release_not_retried_and_success_recorded(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            state = root / 'state.json'
            state.write_text(json.dumps({'installed': 'v0.1.0'}))
            with patch('release_update.get_latest_release', return_value=release()), \
                    patch('release_update.fetch_package', return_value=root), \
                    patch('release_update.apply_package', side_effect=RuntimeError('update failed')) as apply:
                with self.assertRaises(RuntimeError):
                    poll(state, root)
                with self.assertRaises(RuntimeError):
                    poll(state, root)
                apply.assert_called_once()
            self.assertEqual(json.loads(state.read_text())['installed'], 'v0.1.0')
            with patch('release_update.get_latest_release', return_value=release('v0.3.0')), \
                    patch('release_update.fetch_package', return_value=root), \
                    patch('release_update.apply_package') as apply:
                poll(state, root)
                poll(state, root)
                apply.assert_called_once()
            self.assertEqual(json.loads(state.read_text()), {'installed': 'v0.3.0'})

    def test_schema_preflight_refuses_migration_in_isolated_copy(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'ops').mkdir()
            data = root / 'data'
            data.mkdir()
            (root / 'config.json').write_text(json.dumps({'dataDir': str(data)}))
            database = data / 'herald.db'
            with closing(sqlite3.connect(database)) as db:
                db.execute('CREATE TABLE schema_version (version INTEGER)')
                db.execute('INSERT INTO schema_version VALUES (4)')
                db.commit()

            def snapshot(command, **kwargs):
                copy = Path(command[-1]) / 'snapshot.db'
                copy.write_bytes(database.read_bytes())
                return str(copy)

            def migrate(command, **kwargs):
                settings = json.loads(Path(command[2]).read_text())
                with closing(sqlite3.connect(Path(settings['dataDir']) / 'herald.db')) as db:
                    db.execute('INSERT INTO schema_version VALUES (5)')
                    db.commit()

            with patch('release_update.subprocess.check_output', side_effect=snapshot), \
                    patch('release_update.subprocess.run', side_effect=migrate):
                with self.assertRaisesRegex(RuntimeError, 'schema'):
                    verify_schema(root, root)
            with closing(sqlite3.connect(database)) as db:
                self.assertEqual(db.execute('SELECT MAX(version) FROM schema_version').fetchone(), (4,))


if __name__ == '__main__':
    unittest.main()
