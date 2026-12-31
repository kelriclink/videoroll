"""Regression checks with stubbed service manager and DB. No root required."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import uuid

from checkpoints import inventory

HERE = Path(__file__).resolve().parent


class WorkerTests(unittest.TestCase):
    def test_deploy_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            for name, script in {
                'docker': 'echo "$PAUSED"',
                'systemctl': 'if [ "$1" = show ]; then echo "$OLD"; else echo "$@"; fi',
            }.items():
                stub = Path(tmp, name)
                stub.write_text('#!/bin/sh\n' + script + '\n')
                stub.chmod(0o755)

            def run(*args, paused='t', old='inactive'):
                return subprocess.run([HERE / 'workerctl', *args], capture_output=True, text=True,
                                      env=dict(PATH=tmp + ':/usr/bin', PAUSED=paused, OLD=old))

            for args in [('start', 'publish'), ('enable', 'all', '--reviewed'),
                         ('start', 'subtitle-service', '--reviewed')]:
                self.assertNotEqual(run(*args).returncode, 0)
            args = ('start', 'subtitle', '--reviewed')
            for value in ('f', '', 'true'):
                self.assertNotEqual(run(*args, paused=value).returncode, 0)
            self.assertNotEqual(run(*args, old='activating').returncode, 0)
            self.assertEqual(run(*args).stdout, 'start videoroll-c-subtitle-worker.service\n')
            self.assertEqual(run('stop', 'publish', paused='f').stdout,
                             'stop videoroll-c-publish-worker.service\n')

    def test_inventory(self):
        with tempfile.TemporaryDirectory() as tmp:
            task, job = uuid.uuid4(), uuid.uuid4()
            work = Path(tmp, 'v2', 'sub', str(task), str(job), 'work')
            work.mkdir(parents=True)
            for name in ('asr-00000.json', 'translation-00000.progress.json', 'translation-00001.json'):
                (work / name).write_text('{}')
            (work / 'asr-00001.json').symlink_to('/dev/null')
            self.assertEqual(inventory(Path(tmp), task, job),
                             dict(asr=1, partial=1, translation=1, inspect_nonfile_or_empty=1))


if __name__ == '__main__':
    unittest.main()
