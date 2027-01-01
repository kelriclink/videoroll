#!/usr/bin/env python3
"""Plan (default) or atomically rehome two verified legacy inference paths.

Never source an env file, print other values, install binaries or restart services.
The legacy helper is retained ONLY for embedding; see RUST_RETIREMENT.md.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import stat
import tempfile

LEGACY = 'VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE'
EMBED = 'VIDEOROLL_C_EMBEDDING_INFERENCE'
METRICS = 'VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE'
FILES = {LEGACY: 'videoroll-native-inference', METRICS: 'libvideoroll-whisper-metrics.so'}
ASSIGN = re.compile(r'^\s*(?:export\s+)?(' + '|'.join((LEGACY, EMBED, METRICS)) + r')\s*=(.*)$')
SAFE_PATH = re.compile(r'/[A-Za-z0-9_./+\-]+\Z')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def trusted(path, executable=False, config=False):
    require(path.is_absolute() and '..' not in path.parts, 'absolute normalized path required')
    for parent in reversed(path.parents):
        info = parent.lstat()
        require(stat.S_ISDIR(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
                f'untrusted directory: {parent}')
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
            f'untrusted regular file: {path}')
    require(not executable or (info.st_mode & 0o111 and not info.st_mode & 0o6000),
            f'not an executable: {path}')
    require(not config or stat.S_IMODE(info.st_mode) == 0o600, 'env file must be root-owned mode 0600')
    return info


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').digest()


def equivalent(old, new, executable):
    trusted(old, executable)
    trusted(new, executable)
    require(digest(old) == digest(new), f'content mismatch: {old.name}')


def rewrite(text, bindir, verify=equivalent):
    require(bool(SAFE_PATH.fullmatch(str(bindir))) and '..' not in bindir.parts,
            'bin directory must be an absolute simple path without parent traversal')
    lines = text.splitlines(keepends=True)
    entries = {}
    for index, line in enumerate(lines):
        match = ASSIGN.match(line.rstrip('\r\n'))
        if not match:
            continue
        key, raw = match.groups()
        require(key not in entries, f'duplicate managed key: {key}')
        values = shlex.split(raw, comments=True)
        if key == EMBED and values in ([], ['']):
            entries[key] = (index, None)  # Explicit disable must survive migration.
            continue
        require(len(values) == 1 and bool(SAFE_PATH.fullmatch(values[0])),
                f'unsupported managed value: {key}')
        require('..' not in Path(values[0]).parts, f'parent traversal in managed value: {key}')
        entries[key] = (index, Path(values[0]))
    changes = []
    for key, name in FILES.items():
        if key not in entries:
            continue
        index, old = entries[key]
        target = bindir / name
        # Never guess at custom installations or replace a different executable.
        historical = re.fullmatch(r'.*/releases/rust-[^/]+/bin/' + re.escape(name), str(old))
        if old != target and not historical:
            continue
        verify(old, target, key == LEGACY)
        if old != target:
            lines[index] = f'{key}={target}\n'
            changes.append((key, target))
        if key == LEGACY and EMBED not in entries:
            if not lines[index].endswith('\n'):
                lines[index] += '\n'
            lines[index] += ('# Optional embedding-only adapter; never used for C ASR/VAD/devices.\n'
                             f'{EMBED}={target}\n')
            changes.append((EMBED, target))
    return ''.join(lines), changes


def apply(path, original, updated, identity):
    require(os.geteuid() == 0, 'writing requires root')
    current = trusted(path, config=True)
    require((current.st_dev, current.st_ino, current.st_mtime_ns, current.st_size) == identity and
            path.read_text() == original, 'env changed since planning; re-run')
    backup = path.with_name(path.name + '.pre-c-rust-retirement')
    # Exclusive backup; never overwrite a previous operator recovery point.
    fd = os.open(backup, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, 'w') as stream:
        stream.write(original)
        stream.flush()
        os.fsync(stream.fileno())
    fd, temporary = tempfile.mkstemp(prefix='.' + path.name + '.', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as stream:
            os.fchmod(stream.fileno(), 0o600)
            stream.write(updated)
            stream.flush()
            os.fsync(stream.fileno())
        # Backup/temp paths are same-parent, exclusively created root files.
        require(path.read_text() == original and path.stat().st_ino == identity[1],
                'env changed during write; original left in place')
        os.replace(temporary, path)
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    return backup


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('env', type=Path)
    parser.add_argument('--bin-dir', type=Path, default=Path('/opt/videoroll/bin'))
    parser.add_argument('--write', action='store_true', help='explicit config write; never restarts services')
    args = parser.parse_args()
    info = trusted(args.env, config=True)
    original = args.env.read_text()
    updated, changes = rewrite(original, args.bin_dir)
    for key, target in changes:
        print(f'{"WRITE" if args.write else "PLAN"} {key}={target}')
    if changes and args.write:
        identity = (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size)
        print(f'Backup: {apply(args.env, original, updated, identity)}')
    print('No service restart. Existing processes keep their original environment.' if changes else 'No managed changes.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        raise SystemExit(f'Refused: {error}') from None
