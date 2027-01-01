"""Offline deployment-path regression: no services, DB, GPU or root writes."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[3]


class DeploymentPaths(unittest.TestCase):
    def test_sau_launcher_keeps_configured_paths_and_minimal_environment(self):
        env = dict(DATABASE_URL='postgresql+psycopg://fixture/unused',
                   INTERNAL_API_SECRET='fixture-only', PATH='/usr/bin:/bin', HOME='/nonexistent',
                   SAU_LAUNCH_DIR='/custom launch', SAU_RUNTIME_DIR='/custom runtime',
                   SAU_EXECUTABLE='/custom executable/sau', SAU_COOKIES_DIR='/custom cookies',
                   SAU_CHECKER_PATH='/custom checker', VIDEOROLL_V2_SAU_CHECKER_BIND='127.0.0.1:19088',
                   DO_NOT_INHERIT='private')
        with mock.patch.dict(os.environ, env, clear=True), mock.patch('sys.argv', ['start.py', 'checker']), \
                mock.patch('os.execve') as execute:
            runpy.run_path(str(ROOT / 'backend/c/deploy/sau/start.py'), run_name='launcher_test')
            program, argv, child = execute.call_args.args
        self.assertEqual(program, env['SAU_CHECKER_PATH'])
        self.assertEqual(argv, [program])
        for key in ('SAU_RUNTIME_DIR', 'SAU_EXECUTABLE', 'SAU_COOKIES_DIR'):
            self.assertEqual(child[key], env[key])
        self.assertEqual(child['VIDEOROLL_V2_SAU_BIND'], env['VIDEOROLL_V2_SAU_CHECKER_BIND'])
        self.assertEqual(child['DATABASE_URL'], 'postgresql://fixture/unused')
        self.assertNotIn('DO_NOT_INHERIT', child)

    def test_sau_api_binary_and_bind(self):
        env = dict(DATABASE_URL='postgresql://fixture/unused', INTERNAL_API_SECRET='fixture-only',
                   PATH='/usr/bin:/bin', HOME='/nonexistent', SAU_API_PATH='/custom/api',
                   VIDEOROLL_V2_SAU_BIND='127.0.0.1:19087')
        with mock.patch.dict(os.environ, env, clear=True), mock.patch('sys.argv', ['start.py', 'api']), \
                mock.patch('os.execve') as execute:
            runpy.run_path(str(ROOT / 'backend/c/deploy/sau/start.py'), run_name='launcher_test')
            program, argv, child = execute.call_args.args
        self.assertEqual(argv, ['/custom/api', 'service', 'social-publisher'])
        self.assertEqual(program, '/custom/api')
        self.assertEqual(child['VIDEOROLL_V2_SAU_BIND'], env['VIDEOROLL_V2_SAU_BIND'])

    def test_release_root_and_role_bind(self):
        with tempfile.TemporaryDirectory(prefix='vr configured release ') as tmp:
            binary = Path(tmp) / 'bin/videoroll-v2'
            binary.parent.mkdir()
            binary.write_text('#!/bin/sh\nprintf "%s|%s\\n" "$VIDEOROLL_V2_BIND" "$*"\n')
            binary.chmod(0o700)
            env = dict(os.environ, VIDEOROLL_RELEASE_ROOT=tmp, VIDEOROLL_V2_API_BIND='127.0.0.1:29080',
                       VIDEOROLL_ALLOW_LEGACY_RUST='1')
            result = subprocess.check_output(['bash', str(ROOT / 'deploy/rust-native/run-role.sh'), 'api'],
                                             env=env, text=True)
            self.assertEqual(result.strip(), '127.0.0.1:29080|api')

    def test_gpu_sampler_destination_only(self):
        with mock.patch.dict(os.environ, {'GPU_MEMORY_SAMPLE_DIR': '/custom samples'}):
            values = runpy.run_path(str(ROOT / 'deploy/rust-native/gpu-memory-sampler.py'),
                                   run_name='sampler_test')
        self.assertEqual(values['ROOT'], Path('/custom samples'))


if __name__ == '__main__':
    unittest.main()
