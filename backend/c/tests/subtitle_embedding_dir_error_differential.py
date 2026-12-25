#!/usr/bin/env python3
"""B67 qualified ModelDirRequest wire errors; no model/device/real filesystem.

prepare SCRATCH: extract exact Rust derive, write pinned standalone oracle source.
compare RUST_ORACLE C_DRIVER: execute pure comparisons in a private netns.
wire: actual canonical API/HMAC on disposable Unix PG + owned synthetic tree.
Build and invocation are separate reviewed steps; no cargo or network in this script.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[3]
PATH = "/subtitle/embedding/models/list"


def inputs():
    rng = random.Random(67001)
    ws = ["", " ", "\t", "\n", "\r\n", "\n  "]
    keys = ['"model_dir"', '"model_\\u0064ir"', '"\\u006dodel_dir"']
    invalid = ["true", "false", "{}", "[]", '{"ignored":1}', '[null,{"a":false}]']
    preceding = ['"unknown":{"a":[1,{"x":"\\\"}"}]}', '"界":1e1000', '"model_dir\\u0000":[false,1e1000]']
    result = []
    for i in range(60):
        w = lambda: rng.choice(ws)
        key, value = rng.choice(keys), invalid[i % len(invalid)]
        prefix = rng.choice(preceding) + w() + "," + w() if i % 3 != 0 else ""
        result.append(w() + "{" + w() + prefix + key + w() + ":" + w() + value + w() + "}" + w())
        if i < 20:
            result.append(w() + "[" + w() + value + w() + "]" + w())
        if i < 24:
            result.append(w() + "{" + w() + key + w() + ":" + w() + "null," + w()
                          + prefix + rng.choice(keys) + w() + ":" + w() + value + w() + "}" + w())
        if i < 18:
            # Original visitor errors on first typed invalid field, not the later duplicate.
            result.append("{" + key + ":" + value + "," + rng.choice(keys) + ":null}")
    return list(dict.fromkeys(result))


def prepare(root):
    assert root.is_absolute() and root.is_dir()
    p = root / "oracle"
    p.mkdir()
    (p / "src").mkdir()
    source = (ROOT / "rust/src/subtitle_embedding_v1.rs").read_text()
    match = re.search(r'#\[derive\(Deserialize\)\]\nstruct ModelDirRequest \{\n    model_dir: Option<String>,\n\}', source)
    assert match
    (p / "Cargo.toml").write_text("""[package]
name="vr-b67-model-dir-oracle"
version="0.0.0"
edition="2021"
[dependencies]
axum={version="=0.8.9",default-features=false,features=["json"]}
serde={version="=1.0.229",features=["derive"]}
serde_json="=1.0.154"
serde_path_to_error="=0.1.20"
""")
    (p / "src/main.rs").write_text("use serde::Deserialize;\n" + match.group(0) + r'''
fn main() {
    let s = std::env::args().nth(1).expect("synthetic body");
    match axum::Json::<ModelDirRequest>::from_bytes(s.as_bytes()) {
        Ok(v) => { let _=v.model_dir; print!("200\t"); }
        Err(e) => print!("{}\t{}", e.status().as_u16(), e.body_text()),
    }
}
''')
    print("Prepared exact original derive and pinned Axum/serde oracle", flush=True)


def namespace():
    parent = os.environ["VIDEOROLL_B67_PARENT_NETNS"]
    assert re.fullmatch(r"net:\[[0-9]{1,20}\]", parent)
    assert os.readlink("/proc/self/ns/net") not in (parent, os.readlink("/proc/1/ns/net"))
    links = json.loads(subprocess.check_output(["ip", "-j", "link", "show"], text=True))
    assert len(links) == 1 and links[0]["ifname"] == "lo" and "UP" in links[0]["flags"]
    for af in ("-4", "-6"):
        assert json.loads(subprocess.check_output(["ip", af, "-j", "route", "show"], text=True)) == []
    assert not any(k.startswith(("PG", "DOCKER_")) or "proxy" in k.lower() for k in os.environ)


def digest(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def binary_check(p, key):
    assert p.is_absolute() and p.is_file()
    expected = os.environ[key]
    assert re.fullmatch(r"[0-9a-f]{64}", expected) and digest(p) == expected


def compare(rust, c):
    namespace()
    binary_check(rust, "VIDEOROLL_B67_ORACLE_SHA256")
    binary_check(c, "VIDEOROLL_B67_DRIVER_SHA256")
    cases = inputs()
    for s in cases:
        a, b = [subprocess.check_output([str(x), s], text=True, timeout=5) for x in (rust, c)]
        assert a.startswith("422\t") and a == b, (repr(s), a, b)
    subprocess.run([str(c)], check=True, timeout=10)
    binary_check(rust, "VIDEOROLL_B67_ORACLE_SHA256")
    binary_check(c, "VIDEOROLL_B67_DRIVER_SHA256")
    print(f"PASS {len(cases)} actual pinned Axum/C qualified typed errors + existing parser unit", flush=True)


def post(port, prefix, headers, body):
    req = Request(f"http://127.0.0.1:{port}{prefix}{PATH}", method="POST",
                  data=body.encode(), headers=dict(headers, **{"Content-Type": "application/json"}))
    try:
        r = urlopen(req, timeout=12)
    except HTTPError as e:
        r = e
    with r:
        return r.status, r.headers.get("Content-Type", ""), r.read()


def service(binary, root, db, env, secret, token):
    import canonical_import_presets_wire as wire
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    argv = [str(binary), "service", "subtitle-service"]
    trace = root / "trace"
    service_env = dict(env, HOME=str(root), DATABASE_URL=db,
                       VIDEOROLL_V2_STORAGE_ROOT=str(root), VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",
                       VIDEOROLL_V2_INTERNAL_TOKEN=token, INTERNAL_API_SECRET=secret,
                       VIDEOROLL_V2_YT_DLP="/bin/false", VIDEOROLL_V2_WORKERS="1",
                       VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false", VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
                       VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false", VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false")
    log = (root / "service.log").open("wb")
    try:
        p = subprocess.Popen(["strace", "-ff", "-qq", "-s", "4096", "-e", "trace=execve,execveat,connect",
                              "-o", str(trace), *argv], env=service_env, stdout=log, stderr=log, start_new_session=True)
    except BaseException:
        log.close()
        raise
    instance = (p, log, port, trace, argv)
    try:
        for _ in range(150):
            assert p.poll() is None
            try:
                if wire.request(port, "/health")[0] == 200:
                    return instance
            except OSError:
                pass
            time.sleep(.1)
        raise AssertionError("traced service unavailable")
    except BaseException:
        wire.stop(instance)
        raise


def actual():
    import canonical_import_presets_wire as wire
    import source_recovery_differential as f
    import subtitle_dictionary_differential as read
    namespace()
    binaries = [f.RUST.resolve(strict=True), f.C.resolve(strict=True)]
    keys = ["VIDEOROLL_RUST_TEST_SHA256", "VIDEOROLL_C_TEST_SHA256"]
    for b, k in zip(binaries, keys):
        binary_check(b, k)
    with tempfile.TemporaryDirectory(prefix="vr-b67-model-dir-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
               "HOME": str(root), "LC_ALL": "C"}
        pg = wire.PrivatePG(root, env)
        instances = []
        try:
            db = pg.start()
            models = root / "configured"
            models.mkdir()
            (models / "dummy").mkdir()
            (models / "dummy" / "marker").write_bytes(b"synthetic")
            data = json.dumps({"rag_embedding_model_dir": str(models)})
            # Disposable marker-only settings; do not retrieve/decode any credential.
            pg.docker("exec", pg.container, "psql", "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1",
                      "-c", f"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate','{data}'::jsonb,5) "
                            "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=5",
                      stdout=subprocess.DEVNULL)
            for i, binary in enumerate(binaries):
                api_home = root / f"api{i}"
                svc_home = root / f"svc{i}"
                api_home.mkdir()
                svc_home.mkdir()
                instances.append(wire.launch(binary, api_home, db, f.TOKEN, env))
                instances.append(service(binary, svc_home, db, env, read.SECRET, f.TOKEN))
            before = pg.snapshot()
            pairs = ((0, 2, "/api/v1", read.API), (1, 3, "", read.HEADER))
            cases = inputs()
            for ri, ci, prefix, h in pairs:
                for body in cases:
                    a, b = [post(instances[i][2], prefix, h, body) for i in (ri, ci)]
                    assert a == b and a[0] == 422, (repr(body), a, b)
                for body in ("{}", "[null]", '{"unknown":1e1000}', '{"model_dir":null}'):
                    a, b = [post(instances[i][2], prefix, h, body) for i in (ri, ci)]
                    assert a[:2] == b[:2] and a[0] == 200 and json.loads(a[2]) == json.loads(b[2]) == [
                        {"name": "dummy", "path": str(models / "dummy"), "size_bytes": 9}], (a,b)
                for i in (ri, ci):
                    assert post(instances[i][2], prefix, {}, cases[0])[0] == 401
            assert pg.snapshot() == before
        finally:
            try:
                for instance in reversed(instances):
                    wire.stop(instance)
                for instance in instances:
                    wire.trace_check(instance, pg.socket)
            finally:
                pg.close()
        for b, k in zip(binaries, keys):
            binary_check(b, k)
        print(f"PASS actual canonical API/HMAC {len(cases)*2} qualified errors, 8 success pairs, auth refusals, private PG unchanged/traced/removed", flush=True)


def main():
    p = argparse.ArgumentParser()
    modes = p.add_subparsers(dest="mode", required=True)
    a = modes.add_parser("prepare")
    a.add_argument("scratch", type=Path)
    b = modes.add_parser("compare")
    b.add_argument("rust", type=Path)
    b.add_argument("c", type=Path)
    modes.add_parser("wire")
    args = p.parse_args()
    if args.mode == "prepare":
        prepare(args.scratch)
    elif args.mode == "compare":
        compare(args.rust, args.c)
    else:
        actual()


if __name__ == "__main__":
    main()
