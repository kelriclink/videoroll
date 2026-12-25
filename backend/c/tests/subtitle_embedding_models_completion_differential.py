#!/usr/bin/env python3
"""Complete canonical embedding inventory operation in owned private fixtures only.

Requires fresh net + mount namespaces and env-i, exact binary hashes.
No creation, enumeration or read of actual host model data. Default root
is exercised only by binding an owned synthetic /models in private mount ns.
"""
import contextlib
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import secrets
import stat
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import canonical_import_presets_wire as wire
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_embedding_dir_error_differential import binary_check, namespace, service

POST = "/subtitle/embedding/models/list"
GET = "/subtitle/embedding/models"


def http(port, prefix, headers, method="POST", body="{}", mime="application/json"):
    h = dict(headers)
    if method == "POST" and mime is not None:
        h["Content-Type"] = mime
    req = Request(f"http://127.0.0.1:{port}{prefix}{POST if method == 'POST' else GET}",
                  method=method, data=body.encode() if method == "POST" else None, headers=h)
    try:
        r = urlopen(req, timeout=15)
    except HTTPError as e:
        r = e
    with r:
        raw = r.read(8 * 1024 * 1024 + 1)
        assert len(raw) <= 8 * 1024 * 1024
        ct = r.headers.get("Content-Type", "")
        return r.status, ct, json.loads(raw) if ct.startswith("application/json") else raw.decode()


def mount_namespace():
    expected = os.environ["VIDEOROLL_B69_PARENT_MNTNS"]
    assert re.fullmatch(r"mnt:\[[0-9]{1,20}\]", expected)
    assert os.readlink("/proc/self/ns/mnt") not in (expected, os.readlink("/proc/1/ns/mnt"))
    subprocess.run(["mount", "--make-rprivate", "/"], check=True, timeout=5)
    # No shared/slave propagation may allow any mount to escape this namespace.
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        assert not any(v.startswith(("shared:", "master:", "propagate_from:"))
                       for v in line.split(" - ", 1)[0].split()[6:])


@contextlib.contextmanager
def synthetic_default(root, stop_instances):
    target = Path("/models")
    owned = root / "default-models"
    owned.mkdir()
    (owned / "embeddings").mkdir()
    (owned / "embeddings" / "default-marker").mkdir()
    (owned / "embeddings" / "default-marker" / "bytes").write_bytes(b"synthetic")
    try:
        old = target.lstat()
    except FileNotFoundError:
        print("HOLD actual default path; /models absent; no host creation", flush=True)
        yield False
        return
    if not stat.S_ISDIR(old.st_mode):
        print("HOLD actual default path; /models is not a non-symlink directory", flush=True)
        yield False
        return
    # The namespace is already distinct and recursively private. Do not inspect
    # host children; bind the entire synthetic model root over the existing path.
    result = subprocess.run(["mount", "--bind", str(owned), str(target)], timeout=5)
    cur = target.lstat()
    original = (old.st_dev, old.st_ino)
    synthetic = (owned.stat().st_dev, owned.stat().st_ino)
    if result.returncode:
        assert (cur.st_dev, cur.st_ino) == original
        print("HOLD actual default path; private bind unavailable", flush=True)
        yield False
        return
    try:
        assert (cur.st_dev, cur.st_ino) == synthetic
        assert (target / "embeddings").stat().st_ino == (owned / "embeddings").stat().st_ino
        yield True
    finally:
        # Never restore the real mount view while fixture APIs are live.
        stop_instances()
        # Reconfirm ownership before touching anything.
        cur = target.lstat()
        assert (cur.st_dev, cur.st_ino) == synthetic
        subprocess.run(["umount", str(target)], check=True, timeout=5)
        restored = target.lstat()
        assert (restored.st_dev, restored.st_ino) == original
        print("PASS owned default bind removed; original directory identity restored", flush=True)


def seed(pg, config):
    predicate = "DELETE FROM app_settings WHERE key='subtitle.translate'"
    if config is not None:
        data = json.dumps(config, ensure_ascii=False).replace("'", "''")
        predicate = ("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate','"
                     + data + "'::jsonb,5) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=5")
    pg.docker("exec", pg.container, "psql", "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1",
              "-c", predicate, stdout=subprocess.DEVNULL)


def wait_for(predicate, seconds=4):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.05)
    raise AssertionError("private lock/admission not observed")


@contextlib.contextmanager
def hold_settings(pg):
    label = "vr-b69-" + secrets.token_hex(12)
    proc = subprocess.Popen(["docker", "--host", "unix:///var/run/docker.sock", "exec", "-i",
                             "-e", "PGAPPNAME=" + label, pg.container, "psql", "-U", "postgres",
                             "-Atq", "-v", "ON_ERROR_STOP=1"], env=pg.env,
                            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        proc.stdin.write(b"BEGIN; LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE;\n")
        proc.stdin.flush()
        wait_for(lambda: pg.sql(f"SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE application_name='{label}' AND state='idle in transaction')") == "t")
        yield
    finally:
        if proc.poll() is None:
            try:
                proc.stdin.write(b"ROLLBACK;\n\\q\n")
                proc.stdin.flush()
            except (BrokenPipeError, ValueError):
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        proc.stdin.close()


def actual():
    assert __debug__
    namespace()
    mount_namespace()
    binaries = [f.RUST.resolve(strict=True), f.C.resolve(strict=True)]
    hashes = ["VIDEOROLL_RUST_TEST_SHA256", "VIDEOROLL_C_TEST_SHA256"]
    for b, k in zip(binaries, hashes):
        binary_check(b, k)
    with tempfile.TemporaryDirectory(prefix="vr-b69-model-inventory-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
               "HOME": str(root), "LC_ALL": "C"}
        pg = wire.PrivatePG(root, env)
        instances = []
        normal = 0
        auth_count = 0
        limit_pairs = 0
        generic_pairs = 0
        default_pairs = 0

        def stop_instances():
            stopped = []
            while instances:
                instance = instances[-1]
                if instance[0].poll() is None:
                    wire.stop(instance)
                else:
                    instance[1].close()
                assert instance[0].poll() is not None
                stopped.append(instances.pop())
            for instance in stopped:
                wire.trace_check(instance, pg.socket)

        try:
            db = pg.start()
            configured = root / " configured "
            configured.mkdir()
            (configured / "Configured").mkdir()
            (configured / "Configured" / "bytes").write_bytes(b"abc")
            override = root / " override "
            override.mkdir()
            outside = root / "outside"
            outside.mkdir()
            canary = outside / "canary"
            canary.write_bytes(b"x" * 777)
            for i, name in enumerate(("A", "a", "Ω", ".hidden", "b-model")):
                d = override / name
                d.mkdir()
                (d / "weights").write_bytes(b"x" * (i + 3))
            (override / "A" / "nested").mkdir()
            (override / "A" / "nested" / "data").write_bytes(b"abcd")
            os.link(override / "A" / "weights", override / "A" / "hardlink")
            (override / "A" / "symlink").symlink_to(canary)
            (override / "A" / "cycle").symlink_to(override / "A")
            (override / "external").symlink_to(outside)
            (override / "regular").write_bytes(b"not a model")
            os.mkfifo(override / "b-model" / "fifo")
            bad = os.fsencode(override) + b"/bad-\xff"
            os.mkdir(bad)
            with open(bad+b"/data", "wb") as out:
                out.write(b"bytes")
            alias = root / "root-link"
            alias.symlink_to(override)
            absent = root / "absent"
            broken = root / "broken"
            broken.symlink_to(absent)
            expected_sizes = {"A":10, "a":4, "Ω":5, ".hidden":6, "b-model":7, "bad-�":5}
            # Use a synthetic path prior to API startup; never permit a genuine default.
            seed(pg, {"rag_embedding_model_dir": str(configured)})
            with synthetic_default(root, stop_instances) as bound:
                for i, binary in enumerate(binaries):
                    api_home = root / f"api{i}"
                    svc_home = root / f"svc{i}"
                    api_home.mkdir()
                    svc_home.mkdir()
                    instances.append(wire.launch(binary, api_home, db, f.TOKEN, env))
                    instances.append(service(binary, svc_home, db, env, read.SECRET, f.TOKEN))
                pairs = ((0, 2, "/api/v1", read.API), (1, 3, "", read.HEADER))

                def paired(body="{}", method="POST", expected=200, exact=True, mime="application/json"):
                    nonlocal normal, generic_pairs
                    for ri, ci, prefix, headers in pairs:
                        a, b = [http(instances[i][2], prefix, headers, method, body, mime) for i in (ri, ci)]
                        assert a[:2] == b[:2] and a[0] == expected, (body[:200], a[:2], b[:2])
                        if exact:
                            assert a == b, (body[:200], a[0], str(a[2])[:500], str(b[2])[:500])
                            normal += 1
                        else:
                            generic_pairs += 1
                    return a[2]

                before = pg.snapshot()
                configured_expected = [{"name":"Configured", "path":str(configured / "Configured"), "size_bytes":3}]
                assert paired(method="GET") == configured_expected
                for body in ("{}", '{"model_dir":null}', '{"model_dir":""}', '{"model_dir":" 　"}',
                             '[null]', '{"unknown":1e1000}', '{"unknown":{"a":[-1e1000,1e-99999]}}'):
                    assert paired(body) == configured_expected
                for path in (str(override), str(override)+"/", os.path.relpath(override, Path.cwd()), str(alias)):
                    value = paired(json.dumps({"model_dir":path}, ensure_ascii=False))
                    assert {x["name"]:x["size_bytes"] for x in value} == expected_sizes
                    assert all(x["path"].startswith(path.rstrip("/") + "/") for x in value)
                assert {x["name"]:x["size_bytes"] for x in paired(json.dumps([str(override)]))} == expected_sizes
                for path in (absent, broken):
                    assert paired(json.dumps({"model_dir":str(path)})) == []
                assert paired(json.dumps({"model_dir":str(override)+"\0ignored"})) == []
                assert paired(json.dumps({"model_dir":str(override/"regular")}), expected=500) == {"detail":"internal server error"}
                for mime in ("application/json; charset=utf-8", "application/problem+json", "APPLICATION/JSON"):
                    assert paired("{}", mime=mime) == configured_expected
                for mime in ("text/plain", "application/json;broken", ""):
                    paired("{}", expected=415, exact=False, mime=mime)
                for body, code, exact in (("",400,True), ("{",400,False), ("null",422,True),
                                          ('{"model_dir":true}',422,True), ('{"model_dir":[]}',422,True),
                                          ('{"model_dir":1}',422,False), ('[null,null]',400,True)):
                    paired(body, expected=code, exact=exact)
                for ri, ci, prefix, _ in pairs:
                    for i in (ri,ci):
                        for method in ("GET","POST"):
                            assert http(instances[i][2], prefix, {}, method)[0] == 401
                            auth_count += 1
                for i in (1,3):
                    assert http(instances[i][2],"",{"x-videoroll-internal-token":"wrong"})[0] == 403
                    auth_count += 1
                assert pg.snapshot() == before
                if bound:
                    default_expected = [{"name":"default-marker", "path":"/models/embeddings/default-marker","size_bytes":9}]
                    for config in (None, {}, {"rag_embedding_model_dir":""}, {"rag_embedding_model_dir":" 　"}):
                        seed(pg, config)
                        before = pg.snapshot()
                        for body in ("{}", '[null]'):
                            assert paired(body) == default_expected
                            default_pairs += len(pairs)
                        assert paired(method="GET") == default_expected
                        default_pairs += len(pairs)
                        assert pg.snapshot() == before
                    print(f"PASS {default_pairs} actual synthetic default-root GET/POST pairs", flush=True)
                else:
                    print("HOLD actual default selection; pure selector previous scope only", flush=True)
                seed(pg, {"rag_embedding_model_dir":str(configured)})
                before = pg.snapshot()
                deep = root / "deep"
                d = deep / "model"
                d.mkdir(parents=True)
                for _ in range(66):
                    d = d / "x"
                    d.mkdir()
                (d / "marker").write_bytes(b"x")
                wide = root / "wide"
                wide.mkdir()
                for i in range(4097):
                    (wide / f"model{i:04}").mkdir()
                long_root = root / "response"
                for i in range(9):
                    long_root = long_root / ("x"*128 + str(i))
                long_root.mkdir(parents=True)
                for i in range(4096):
                    (long_root / f"m{i:04}").mkdir()
                for bounded in (deep, wide, long_root):
                    body = json.dumps({"model_dir":str(bounded)})
                    for ri, ci, prefix, headers in pairs:
                        r = http(instances[ri][2],prefix,headers,body=body)
                        c = http(instances[ci][2],prefix,headers,body=body)
                        assert r[0] == 200 and c[0] == 503, (bounded.name,r[0],c[0])
                        limit_pairs += 1
                assert pg.snapshot() == before
                # Queue cap is deliberately conservative; exercise actual lock
                # without touching another process/container or opening a host port.
                for i, prefix, headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                    port = instances[i][2]
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        with hold_settings(pg):
                            first = pool.submit(http, port, prefix, headers)
                            wait_for(lambda: pg.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT COALESCE((SELECT value_json FROM app_settings%')") == "t")
                            second = pool.submit(http, port, prefix, headers)
                            time.sleep(.2)
                            assert http(port,prefix,headers)[0] == 503
                            start = time.monotonic()
                            assert wire.request(port,"/health")[0] == 200 and time.monotonic()-start<1.5
                            assert first.result(timeout=10)[0] == 500
                            assert second.result(timeout=10)[0] == 500
                    assert http(port,prefix,headers)[0] == 200
                assert pg.snapshot() == before
                assert canary.read_bytes() == b"x"*777 and not absent.exists()
                assert (override/"A"/"symlink").is_symlink() and alias.is_symlink()
                print(f"PASS {normal} exact normal/status/DTO pairs incl {default_pairs} default, {generic_pairs} status/MIME pairs with unqualified error text, {limit_pairs} deliberate depth/rows/response holds, {auth_count} auth refusals, two lock/queue/recovery cases", flush=True)
                # Stop before removing the synthetic default mount.
                stop_instances()
        finally:
            try:
                stop_instances()
            finally:
                pg.close()
        for b, k in zip(binaries, hashes):
            binary_check(b, k)
        print("PASS strict private PG unchanged/traced/removed, all pre/post binary fences", flush=True)


if __name__ == "__main__":
    actual()
