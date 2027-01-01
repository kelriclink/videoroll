"""Offline retirement regressions; never reads production env or starts a service."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[3]
SPEC = importlib.util.spec_from_file_location('retirement', ROOT / 'deploy/c/retire-rust-paths.py')
M = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(M)
BIN = Path('/neutral/bin')
OLD = '/opt/example/releases/rust-retained/bin/'


class Retirement(unittest.TestCase):
    def test_plan_preserves_unrelated_secrets_and_is_idempotent(self):
        source = ('# untouched\nDATABASE_URL="postgresql://private:secret@db/unused"\n'
                  f'{M.LEGACY}="{OLD}{M.FILES[M.LEGACY]}"\n'
                  f'{M.METRICS}={OLD}{M.FILES[M.METRICS]}\n')
        verify = mock.Mock()
        updated, changes = M.rewrite(source, BIN, verify)
        self.assertEqual([key for key, _ in changes], [M.LEGACY, M.EMBED, M.METRICS])
        self.assertIn(source.splitlines(keepends=True)[1], updated)
        self.assertNotIn('/releases/rust-', updated)
        self.assertEqual(verify.call_count, 2)
        self.assertEqual(M.rewrite(updated, BIN, verify), (updated, []))

    def test_custom_adapter_is_not_replaced(self):
        source = f'{M.LEGACY}=/custom/embed\n{M.EMBED}=/other/embed\n'
        verify = mock.Mock(side_effect=AssertionError('must not inspect custom files'))
        self.assertEqual(M.rewrite(source, BIN, verify), (source, []))

    def test_explicit_embedding_disable_is_preserved(self):
        source = f'{M.LEGACY}={OLD}{M.FILES[M.LEGACY]}\n{M.EMBED}=""\n'
        updated, changes = M.rewrite(source, BIN, lambda *args: None)
        self.assertEqual(changes, [(M.LEGACY, BIN / M.FILES[M.LEGACY])])
        self.assertIn(f'{M.EMBED}=""\n', updated)

    def test_duplicate_or_executable_shell_text_is_rejected(self):
        for source in (f'{M.LEGACY}=/a\n{M.LEGACY}=/b\n',
                       f'{M.LEGACY}="$(touch /not-executed)"\n',
                       f'{M.METRICS}=/a/../../b\n'):
            with self.assertRaises(ValueError):
                M.rewrite(source, BIN, lambda *args: None)

    def test_verified_bytes_must_match(self):
        with tempfile.TemporaryDirectory() as tmp:
            old, new = Path(tmp) / 'old', Path(tmp) / 'new'
            old.write_bytes(b'original executable')
            new.write_bytes(old.read_bytes())
            with mock.patch.object(M, 'trusted'):
                M.equivalent(old, new, True)
                new.write_bytes(b'different executable')
                with self.assertRaisesRegex(ValueError, 'content mismatch'):
                    M.equivalent(old, new, True)

    def test_writable_ancestor_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'env'
            path.write_text('fixture')
            with self.assertRaises(ValueError):
                M.trusted(path, config=True)

    def test_atomic_apply_has_exclusive_private_backup(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'env'
            original = 'SECRET=preserved\nOLD=/old\n'
            updated = 'SECRET=preserved\nOLD=/neutral\n'
            path.write_text(original)
            path.chmod(0o600)
            info = path.stat()
            identity = (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size)
            with mock.patch.object(M.os, 'geteuid', return_value=0), \
                    mock.patch.object(M, 'trusted', side_effect=lambda p, **kwargs: p.stat()):
                backup = M.apply(path, original, updated, identity)
                self.assertEqual(backup.read_text(), original)
                self.assertEqual(path.read_text(), updated)
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)
                self.assertEqual(backup.stat().st_mode & 0o777, 0o600)
                info = path.stat()
                identity = (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size)
                with self.assertRaises(FileExistsError):
                    M.apply(path, updated, original, identity)
                self.assertEqual(path.read_text(), updated)

    def test_changed_env_refuses_write(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'env'
            path.write_text('SECRET=changed\n')
            info = path.stat()
            identity = (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size)
            with mock.patch.object(M.os, 'geteuid', return_value=0), \
                    mock.patch.object(M, 'trusted', side_effect=lambda p, **kwargs: p.stat()):
                with self.assertRaisesRegex(ValueError, 'env changed'):
                    M.apply(path, 'SECRET=original\n', 'new', identity)
            self.assertEqual(path.read_text(), 'SECRET=changed\n')
            self.assertFalse(path.with_name('env.pre-c-rust-retirement').exists())

    def test_archived_rust_entrypoints_default_to_retired(self):
        env = dict(os.environ)
        env.pop('VIDEOROLL_ALLOW_LEGACY_RUST', None)
        for script in ('run-role.sh', 'stage-release.sh', 'preflight.sh'):
            result = subprocess.run(['bash', str(ROOT / 'deploy/rust-native' / script)],
                                    env=env, capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 2, result)
            self.assertIn('Rust backend retired', result.stderr)

    def test_legacy_rollback_preflight_refuses_live_c(self):
        with tempfile.TemporaryDirectory() as tmp:
            systemctl = Path(tmp) / 'systemctl'
            systemctl.write_text('#!/bin/sh\ncase "$2" in videoroll-c-subtitle-worker.service) echo active;; '
                                 '*) echo inactive;; esac\n')
            systemctl.chmod(0o700)
            env = dict(os.environ, SYSTEMCTL_PATH=str(systemctl), VIDEOROLL_ALLOW_LEGACY_RUST='1')
            result = subprocess.run(['bash', str(ROOT / 'deploy/rust-native/preflight.sh')],
                                    env=env, capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 1, result)
            self.assertIn('videoroll-c-subtitle-worker.service', result.stderr)


if __name__ == '__main__':
    unittest.main()
