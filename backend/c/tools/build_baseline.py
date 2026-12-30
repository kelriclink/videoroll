#!/usr/bin/env python3
"""Reproducible offline C build matrix and disposable PG18 probes (no workers)."""
import argparse
from collections import Counter
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[3]
C = Path('backend/c')
IMAGE = 'pgvector/pgvector:pg18'
INPUTS = [C / name for name in ('CMakeLists.txt', 'cmake', 'include', 'src', 'contracts',
          'third_party', 'tests', 'tools/build-backend.sh', 'tools/build_baseline.py')] + [
    Path('scripts/native/cuda_asr.py'), Path('scripts/native/gpu_cooperative.py'),
    Path('rust/resources/agent-skills'), Path('rust/migrations'),
    Path('rust/tests/bootstrap_legacy_for_integration.sql'), Path('rust/tests/mock_youdub_bridge.py'),
    Path('rust/src/subtitle_model_zip_v1.rs'), Path('rust/src/subtitle_models_v1.rs'),
    # Static Rust-side contracts used by role_preflight_offline.py.
    Path('rust/src/domain.rs'), Path('rust/src/native_deployment.rs'), Path('rust/src/outbox_dispatcher.rs'),
    Path('deploy/rust-native/run-role.sh'), Path('deploy/rust-native/systemd/videoroll-rust.target')]


def manifest(destination=None):
    entries = {}
    for rel in INPUTS:
        src = ROOT / rel
        paths = sorted(src.rglob('*')) if src.is_dir() else [src]
        for path in paths:
            name = path.relative_to(ROOT)
            if '__pycache__' in name.parts or path.is_dir():
                continue
            if path.is_symlink() or not path.is_file():
                raise ValueError(f'not a regular source: {name}')
            data = path.read_bytes()
            entries[str(name)] = hashlib.sha256(data).hexdigest()
            if destination:
                target = destination / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
    return json.dumps(entries, sort_keys=True, indent=2) + '\n'


def output(*args):
    return subprocess.check_output(args, text=True, timeout=30).strip()


def probe(binary, storage):
    # Imported only from our frozen copy. Never inherit caller DB or HTTP settings.
    os.environ['VIDEOROLL_RUST_TEST_BINARY'] = '/nonexistent/no-rust-worker'
    sys.path.insert(0, str(ROOT / C / 'tests'))
    import source_recovery_differential as fixture
    try:
        url = fixture.initialize()
        if urlsplit(url).hostname != '127.0.0.1' or not urlsplit(url).port:
            raise RuntimeError('expected disposable loopback database')
        version = fixture.sql("SELECT current_setting('server_version'),extversion "
                              "FROM pg_extension WHERE extname='vector'")
        if not version.startswith('18.') or not version.partition('|')[2]:
            raise RuntimeError('expected PostgreSQL 18 with pgvector')
        print('PostgreSQL|pgvector', version)
        storage.mkdir(mode=0o700)
        instance = fixture.start(binary, storage, url)
        try:
            for path, body in [('/health', {'status': 'ok', 'service': 'videoroll-v2'}),
                               ('/api/v1/health', {'status': 'ok'}), ('/ready', {'database': 'ok'})]:
                result = fixture.request(instance[2], path)
                if result != (200, body):
                    raise RuntimeError((path, result))
                print(path, result)
        finally:
            fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(['docker', 'rm', '-f', '-v', fixture.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL, timeout=30)


def matrix(args, work, evidence, record):
    frozen = work / 'source'
    contents = manifest(frozen)
    if contents != manifest():
        raise RuntimeError('source changed while copying; retry with a stable tree')
    (evidence / 'manifest.json').write_text(contents)
    env = dict(PATH=os.environ['PATH'], HOME=str(work), LC_ALL='C',
               DOCKER_HOST='unix:///var/run/docker.sock', PYTHONDONTWRITEBYTECODE='1',
               CMAKE_BUILD_PARALLEL_LEVEL=str(args.jobs), TMPDIR='/tmp')
    os.environ.clear()
    os.environ.update(env)
    os.chdir(frozen)
    migrations = sorted((frozen / 'rust/migrations').glob('*.sql'))
    record('snapshot', hashlib.sha256(contents.encode()).hexdigest())
    record('migrations', len(migrations), migrations[0].name, migrations[-1].name)
    for tool in ['cc', 'cmake', 'ninja', 'rustc', 'ffmpeg', 'ffprobe']:
        record(output(tool, '-version' if tool.startswith('ff') else '--version').splitlines()[0])
    if not args.sdk_only:
        record('libzip', output('pkg-config', '--modversion', 'libzip'))
    if args.libzip_root:
        header = (args.libzip_root / 'include/zipconf.h').read_text()
        record('SDK', args.libzip_root, re.search(r'LIBZIP_VERSION\s+"([^"]+)"', header)[1])
    for lib in 'libwebsockets libcurl libpq icu-uc expat openssl zlib'.split():
        record(lib, output('pkg-config', '--modversion', lib))
    for feature in ['encoders', 'hwaccels']:
        (evidence / (feature + '.txt')).write_text(output('ffmpeg', '-hide_banner', '-' + feature) + '\n')
    record('image', output('docker', 'image', 'inspect', IMAGE, '--format', '{{.Id}}'))

    def run(label, cmd, **extra):
        path = evidence / (label + '.log')
        with path.open('a') as log:
            result = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, env={**env, **extra})
        if result.returncode:
            raise RuntimeError(f'{label} exited {result.returncode}: {path}')

    minimal = work / 'minimal'
    run('minimal', ['cmake', '-S', C, '-B', minimal, '-G', 'Ninja', '-DVR_WITH_BACKEND_LIBRARIES=OFF'])
    run('minimal', ['cmake', '--build', minimal])
    run('audit', [minimal / 'videoroll-c', 'contract-audit'])
    record('PASS minimal + contract-audit')
    variants = [] if args.sdk_only else [('system', '')]
    if args.sdk_only:
        record('SKIP system: --sdk-only')
    if args.libzip_root:
        variants.append(('sdk', str(args.libzip_root)))
    else:
        record('SKIP sdk: no --libzip-root')
    for label, prefix in variants:
        build = work / label
        run(label, ['sh', C / 'tools/build-backend.sh', build], VR_LIBZIP_ROOT=prefix)
        record('PASS build', label)
        run(label + '-zip', [sys.executable, C / 'tests/whisper_zip_fixture_differential.py',
                             build / 'vr_whisper_zip_fixture_test'],
            VIDEOROLL_ZIP_RLIB=str(args.zip), VIDEOROLL_UUID_RLIB=str(args.uuid),
            VIDEOROLL_BZIP2_NATIVE_DIR=str(args.bz2.parent))
        record('PASS ZIP', label)
        run(label + '-api', [sys.executable, C / 'tools/build_baseline.py', '--probe',
                             build / 'videoroll-c', work / (label + '-storage')])
        record('PASS API + database', label)
    for label in ['minimal', *(name for name, _ in variants)]:
        lines = (evidence / (label + '.log')).read_text(errors='replace').splitlines()
        warnings = [line for line in lines if 'warning:' in line]
        kinds = Counter((line.rsplit(' [', 1)[1].rstrip(']') if ' [-W' in line else 'other')
                        for line in warnings)
        record(label, 'warnings', len(warnings), dict(sorted(kinds.items())))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--libzip-root', type=Path, help='also test unpacked SDK prefix')
    parser.add_argument('--sdk-only', action='store_true', help='skip system libzip build')
    parser.add_argument('--jobs', type=int, default=2, choices=range(1, 9))
    for name in ['zip', 'uuid', 'bz2']:
        parser.add_argument('--' + name, type=Path, required=True, help='offline Rust oracle library file')
    args = parser.parse_args()
    if args.sdk_only and not args.libzip_root:
        parser.error('--sdk-only requires --libzip-root')
    for name in ['libzip_root', 'zip', 'uuid', 'bz2']:
        if value := getattr(args, name):
            setattr(args, name, value.resolve(strict=True))
    evidence = Path(tempfile.mkdtemp(prefix='vr-baseline-evidence-', dir='/tmp'))
    print('evidence', evidence, flush=True)
    with (evidence / 'summary.log').open('w') as summary:
        def record(*parts):
            print(*parts, file=summary, flush=True)
            print(*parts, flush=True)

        record('HEAD', output('git', '-C', ROOT, 'rev-parse', 'HEAD'))
        record('options', vars(args))
        with tempfile.TemporaryDirectory(prefix='vr-build-', dir='/tmp') as tmp:
            matrix(args, Path(tmp), evidence, record)


if __name__ == '__main__':
    if sys.argv[1:2] == ['--probe']:
        probe(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        main()
