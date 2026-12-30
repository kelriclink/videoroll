"""Paired browser and standalone HTTP readers on a private Unix-only PG18 fixture."""
import argparse
from contextlib import ExitStack, contextmanager
import http.client
import json
import os
from pathlib import Path
import sys
import tempfile

from knowledge_canonical_get_differential import (
    Fixture, PATH, namespace_check, start, stop, wire,
)

JSON = "application/json"


def request(port, path, headers, method):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request(method, path, headers=headers)
        response = conn.getresponse()
        assert response.getheader("Location") is None
        media = response.getheader("Content-Type")
        data = response.read(1048577)
        assert len(data) <= 1048576
        if method == "HEAD":
            assert not data
        elif media == JSON:
            data = json.loads(data)
        return response.status, media, data
    finally:
        conn.close()


def same(a, b):
    return a[:2] == b[:2] and wire(a[2], b[2])


def snapshot(f, tables):
    fields = [f"'{table}', (SELECT jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)) FROM {table} t)"
              for table in tables]
    return f.sql("SELECT jsonb_build_object(" + ",".join(fields) + ")::text")


@contextmanager
def paired_readers(role, tables, seed, *, strict_paths=False):
    if not __debug__:
        raise SystemExit("assertions required")
    parser = argparse.ArgumentParser()
    parser.add_argument("--rust", type=Path, default=os.getenv("VIDEOROLL_RUST_TEST_BINARY"))
    parser.add_argument("--c", type=Path, default=os.getenv("VIDEOROLL_C_TEST_BINARY"))
    parser.add_argument("--parent-netns")
    if strict_paths:
        parser.add_argument("--require-raw-path-fidelity", action="store_true")
    args = parser.parse_args()
    binaries = (args.rust, args.c)
    if not all(b and b.is_file() and os.access(b, os.X_OK) for b in binaries):
        parser.error("provide executable --rust and --c binaries")
    rust, c = [b.resolve() for b in binaries]
    assert not rust.samefile(c)
    if not args.parent_netns:
        argv = ["unshare", "-mn", "--propagation", "private", sys.executable, "-B", sys.argv[0],
                "--parent-netns", os.readlink("/proc/self/ns/net"), "--rust", str(rust), "--c", str(c)]
        if strict_paths and args.require_raw_path_fidelity:
            argv.append("--require-raw-path-fidelity")
        os.execvpe("unshare", argv, {"PATH": PATH})
    with tempfile.TemporaryDirectory(prefix="vr-http-read-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            assert role in ("youtube-ingest", "subtitle-service")
            assert tables and all(t.isidentifier() for t in tables)
            f.sql(f"""CREATE ROLE source_reader LOGIN PASSWORD '{f.password}';
                ALTER ROLE source_reader SET default_transaction_read_only = on;
                GRANT SELECT ON {", ".join(tables)} TO source_reader;""")
            db = f.db.replace("//postgres:", "//source_reader:")
            assert db != f.db
            seeded = seed(f)
            with ExitStack() as stack:
                ports = []
                for service in (False, True):
                    for label, binary in (("rust", rust), ("c", c)):
                        label += "-service" if service else "-api"
                        inst = start(binary, label, service, f, role=role, db=db)
                        stack.callback(stop, inst, f)
                        ports.append(inst[2])
                yield f, ports[:2], ports[2:], seeded, args
                after = snapshot(f, tables)
            assert snapshot(f, tables) == after
        finally:
            f.close()
    print("PASS private PG18 cleanup and four traced HTTP roles", flush=True)
