#!/usr/bin/env python3
"""Source contract + real C CLI gates; no backend libraries, sockets or DB."""
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
C = ROOT / 'backend/c'
DEPLOY = ROOT / 'deploy/rust-native'
RUST = ROOT / 'rust/src'
MEDIA_WORKERS = {'download-worker', 'subtitle-worker', 'render-worker', 'dubbing-worker'}
BACKGROUND_WORKERS = {'publish-worker', 'outbox-worker'}


def read(path):
    return path.read_text(encoding='utf-8')


def contracts():
    rust = read(RUST / 'native_deployment.rs')
    c = read(C / 'src/app/standalone_preflight.c')
    audit = read(C / 'src/services/outbox_audit.c')
    outbox = read(RUST / 'outbox_dispatcher.rs')
    for marker in ('SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY',
                   'public._sqlx_migrations', 'missing_migrations', 'invalid_migrations',
                   'legacy_tasks', 'legacy_workflows', 'legacy_operations',
                   'legacy_render_executions', 'uncertain_publications', 'database_collation',
                   'delivery_ledger_ready', 'native_sau_configured_if_required',
                   'internal_secret_configured', 'storage_directory_exists',
                   'VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK', 'VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH'):
        assert marker in rust and marker in c + audit, marker
    handlers = re.findall(r'"([\w.]+)"', outbox.split('const LEGACY_HANDLERS:')[1].split('];')[0])
    catalog = audit.split('legacy_handlers[] = {')[1].split('};')[0]
    assert len(handlers) == 9 and handlers == re.findall(r'"([\w.]+)"', catalog)
    stages = re.findall(r'Stage::(\w+)', read(RUST / 'domain.rs').split('pub const ORDER:')[1].split('];')[0])
    assert stages == ['Download', 'Subtitle', 'Render', 'Dubbing', 'Publish', 'Cleanup']
    main = read(C / 'src/main.c')
    workers = set(re.findall(r'strcmp\(argv\[1\],\s*"([\w-]*worker)"', main))
    assert MEDIA_WORKERS | BACKGROUND_WORKERS <= workers, workers
    assert 'return vr_standalone_preflight(argc == 3)' in main
    print('source: shared preflight markers, 9 legacy handlers; C resident:', sorted(workers))
    print('no dedicated C worker:', [s for s in stages if s.lower() + '-worker' not in workers])


def cli(tmp):
    binary = tmp / 'probe'
    # Do not inherit deployment variables, compiler flags or shared build paths.
    subprocess.run(['cc', '-std=c11', '-Iinclude', 'src/main.c', 'src/app/config.c',
                    'src/app/error.c', 'src/contracts/path_match.c', 'src/contracts/legacy_routes.c',
                    '-o', binary], cwd=C, env={'PATH': '/usr/bin:/bin', 'TMPDIR': str(tmp)},
                   check=True, timeout=30)
    env = dict(DATABASE_URL='offline-only', VIDEOROLL_V2_STORAGE_ROOT=str(tmp),
               VIDEOROLL_V2_INTERNAL_TOKEN='x'*32, INTERNAL_API_SECRET='y'*20,
               VIDEOROLL_V2_STANDALONE='true', VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true')
    count = 0

    def check(command, message, extra=None, code=2):
        nonlocal count
        result = subprocess.run([binary, *command.split()], cwd=tmp, env=env | (extra or {}),
                                capture_output=True, text=True, timeout=3)
        assert result.returncode == code and message in (result.stderr if code else result.stdout), (
            command, message, result.returncode, result.stderr)
        count += 1

    check('config-check', 'bind=127.0.0.1:18080 workers=2 secure_cookies=true', code=0)
    for key in ('ENABLE_LEGACY_PUBLISH', 'COMPAT_WRITE', 'COMPAT_URL', 'LEGACY_ORCHESTRATOR_URL',
                'WORKER_GATEWAY', 'NATIVE_OUTBOX_ONLY', 'SAU_ENABLE_BROWSER_OUTBOX', 'ENABLE_SAU_PUBLISH'):
        check('config-check', 'standalone', {'VIDEOROLL_V2_' + key: 'false' if key == 'NATIVE_OUTBOX_ONLY' else 'true'})
    roles = {'api': ('BIND', 18080), 'bilibili-publisher': ('BIND', 18082),
             'subtitle-service': ('BIND', 18083), 'youtube-ingest': ('BIND', 18084),
             'egress': ('EGRESS_BIND', 18086), 'sau': ('SAU_BIND', 18087)}
    script = read(DEPLOY / 'run-role.sh')
    target = read(DEPLOY / 'systemd/videoroll-rust.target')
    assert set(re.findall(r'videoroll-rust@([\w-]+)\.service', target)) == set(roles) | {'worker'}
    for role, (key, port) in roles.items():
        name = 'VIDEOROLL_V2_' + key
        bind = f'127.0.0.1:{port}'
        # Launchers may expose a role-specific override while retaining the
        # same loopback default. This does not alter the offline CLI contract.
        assignment = re.escape(bind) + r'|\$\{[A-Z0-9_]+:-' + re.escape(bind) + r'\}'
        assert re.search(re.escape(f'{role}) export {name}=') + '(?:' + assignment + ');', script), role
        alias = {'egress': 'egress-gateway', 'sau': 'social-publisher'}.get(role, role)
        command = 'api' if role == 'api' else 'service ' + alias
        check(command, 'HTTP service requires a build', {name: bind})
        check(command, name, {name: 'invalid'})
    check('service youtube-ingest', 'requires explicit')
    flags = {'VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK': 'true',
             'VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH': 'true'}
    check('config-check', 'configuration valid', flags, 0)
    check('service social-publisher', 'HTTP service requires a build', flags)
    for role in sorted(MEDIA_WORKERS | BACKGROUND_WORKERS):
        check(role, 'requires a build with backend libraries')
    check('publish-batch-settle', 'TASK_ID BATCH_ID')
    check('publish-batch-settle task batch', 'requires a build with backend libraries')
    check('worker', 'unknown command')
    check('standalone-preflight --startup', 'requires a full CMake build')
    print(f'CLI: {count} offline checks passed (no backend libraries; not deployment readiness)')


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('requires assertions enabled')
    contracts()
    with tempfile.TemporaryDirectory(prefix='vr-role-preflight-', dir='/tmp') as directory:
        cli(Path(directory))
