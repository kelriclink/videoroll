#!/usr/bin/env python3
"""Offline route admission checks, not a replacement for HTTP/PG parity tests."""
import argparse
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
C = HERE.parent
RUST = C.parents[1] / 'rust'
CANONICAL = '/youtube/sources'
# Same four aliases, two roles and query controls as youtube_gateway_get_differential.py.
ALIASES = ('/youtube/%73ources', '/youtube/sources%2F..%2Fsources',
           '/youtube/./sources', '/youtube//sources')
CONTROLS = (CANONICAL, CANONICAL + '?ignored=%2F..%2F%3F&limit=-1',
            CANONICAL + '/', CANONICAL + '%3Fjunk')
TARGETS = [prefix + p for prefix in ('/api/v1', '') for p in (*CONTROLS, *ALIASES)]


def rust_oracle(temp):
    # Private manifest: only gateway dependencies, resolved from the project's lockfile.
    shutil.copyfile(RUST / 'Cargo.lock', temp / 'Cargo.lock')
    (temp / 'Cargo.toml').write_text(f'''[package]
name = "routes-contract"
version = "0.0.0"
edition = "2024"
[[bin]]
name = "routes-contract"
path = {json.dumps(str(HERE / 'routes_contract_youtube.rs'))}
[dependencies]
axum = "0.8"
clap = {{ version = "4", features = ["derive"] }}
hex = "0.4"
hmac = "0.12"
serde_json = "1"
sha2 = "0.10"
subtle = "2"
tokio = {{ version = "1", features = ["rt", "macros"] }}
tower = {{ version = "0.5", features = ["util"] }}
uuid = "1"
''')
    subprocess.run(['cargo', 'build', '--quiet', '--offline', '-j2', '--target-dir', 'target'],
                   check=True, cwd=temp, timeout=180)
    return temp / 'target/debug/routes-contract'


def c_probe(temp):
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libwebsockets'], text=True)
    exe = temp / 'probe'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', C / 'include',
                    HERE / 'routes_contract_youtube.c', C / 'src/contracts/path_match.c',
                    C / 'src/contracts/legacy_routes.c', *shlex.split(flags), '-o', exe],
                   check=True, cwd=temp, timeout=30)
    return exe


def check(temp):
    def run(exe):
        return subprocess.check_output([exe, *TARGETS], timeout=10, text=True).splitlines()

    rust = run(rust_oracle(temp))
    c = run(c_probe(temp))
    blockers = 0
    for target, reference, probe in zip(TARGETS, rust, c, strict=True):
        browser = target.startswith('/api/v1/')
        local = target.removeprefix('/api/v1')
        allowed = local.partition('?')[0] == CANONICAL
        if allowed:
            expected = [200, 'application/json', '[]']
        elif browser and local == '/youtube/%73ources':
            expected = [404, None, '']  # native Axum fallback, not gateway refusal
        else:
            detail = 'youtube browser operation not found' if browser else 'Not Found'
            expected = [404, 'application/json', json.dumps({'detail': detail}, separators=(',', ':'))]
        if json.loads(reference) != [target, *expected]:
            raise AssertionError((reference, expected))
        original, raw, observed, parsed = probe.split('\t')
        refusal = 'proxy_youtube_browser_operation' if browser and local != '/youtube//sources' else 'none'
        if original != target or raw != ('list_sources' if allowed else refusal):
            raise AssertionError(probe)
        if local in ALIASES and parsed == 'list_sources':
            if observed != ('/api/v1' if browser else '') + CANONICAL:
                raise AssertionError(probe)
            blockers += 1
            print(f'BLOCKER GET {target}: Rust 404, LWS {observed} -> {parsed}')
        elif parsed != raw:
            raise AssertionError(probe)
    print(f'Checked {len(TARGETS)} Rust responses and C route pairs; {blockers} admission blockers')
    return blockers


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require-raw-path-fidelity', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vr-routes-') as directory:
        count = check(Path(directory))
    if args.require_raw_path_fidelity and count:
        raise SystemExit(1)
