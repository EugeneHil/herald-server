import tempfile
import unittest
from collections import namedtuple
from pathlib import Path
from unittest.mock import patch

from monitor import check_backup, check_disk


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


if __name__ == '__main__':
    unittest.main()
