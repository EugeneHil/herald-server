import json
import tempfile
import unittest
from collections import namedtuple
from pathlib import Path
from unittest.mock import patch

from monitor import check_backup, check_disk, run_checks


class MonitorTest(unittest.TestCase):
    def test_missing_and_stale_backup(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            with self.assertRaises(RuntimeError):
                check_backup(path)
            (path / 'herald-snapshot.db').touch()
            check_backup(path)
            with patch('monitor.time.time', return_value=2**40):
                with self.assertRaises(RuntimeError):
                    check_backup(path)

    def test_low_disk_space(self):
        usage = namedtuple('Usage', 'total used free')
        with patch('monitor.shutil.disk_usage', return_value=usage(100, 99, 1)):
            with self.assertRaises(RuntimeError):
                check_disk(Path('.'))

    def test_require_complete_bundle(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'herald-snapshot.db').touch()
            with self.assertRaises(RuntimeError):
                check_backup(path, require_files=True)
            bundle = path / 'herald-full'
            bundle.mkdir()
            (bundle / 'files').mkdir()
            (bundle / 'herald.db').touch()
            self.assertLess(check_backup(path, require_files=True), 5)

    def test_failed_checks_still_publish_other_metrics(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'metrics.json'
            def unavailable():
                raise RuntimeError('probe failed')
            with self.assertRaisesRegex(RuntimeError, 'https'):
                run_checks({'https': unavailable, 'disk_free_bytes': lambda: 1024}, output)
            metrics = json.loads(output.read_text())
            self.assertFalse(metrics['healthy'])
            self.assertEqual(metrics['checks']['disk_free_bytes']['value'], 1024)
            self.assertFalse(metrics['checks']['https']['ok'])
            run_checks({'https': lambda: 200}, output)
            self.assertTrue(json.loads(output.read_text())['healthy'])


if __name__ == '__main__':
    unittest.main()
