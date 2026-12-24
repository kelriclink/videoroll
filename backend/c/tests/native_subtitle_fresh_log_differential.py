#!/usr/bin/env python3
"""Private actual Rust startup header observation vs C fresh header/mirror.
No C settlement, mutable append or asset registration; Rust historical SRT
early-return is used only to observe its original startup prefix.
"""
import json
import os
import re
import secrets
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

import canonical_import_presets_wire as wire
import native_subtitle_tick_new_differential as b64
import native_subtitle_reuse_differential as reuse
import native_subtitle_new_start_differential as new
import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY, sql, setting

CFG = dict(reuse.CFG, native_subtitle_fixture_v1="startup_fresh_log")


def fixture(root):
    x = reuse.fixture(root, config=CFG)
    t, _, j = x["ids"]
    sql(f"DELETE FROM subtitle_jobs WHERE id='{j}'; DELETE FROM assets WHERE task_id='{t}' AND storage_key='{x['log']}'")
    (root / x["log"]).unlink()
    return x


def header(x):
    return f"asr: native subtitle job {x['ids'][2]} started\n".encode()


def claimed(x, seconds=180):
    token = str(uuid4())
    j = x["ids"][2]
    # Explicit synthetic claimed work item: B64 already tested claim itself.
    sql(f"UPDATE operation_inbox SET status='running',attempt_count=1,lease_token='{token}',"
        f"lease_until=clock_timestamp()+interval '{seconds} seconds' WHERE id='{j}'")
    return token


def no_registration(x):
    assert sql(f"SELECT count(*) FROM assets WHERE storage_key='{x['log']}'") == "0"
    assert sql(f"SELECT count(*) FROM storage_objects WHERE storage_key='{x['log']}'") == "0"


def no_mirror(x):
    assert sql(f"SELECT count(*) FROM subtitle_jobs WHERE id='{x['ids'][2]}'") == "0"


def wait_sleep():
    # The only database is private; target our specific fixture marker query.
    for _ in range(100):
        if sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event='PgSleep' "
               "AND query LIKE '%INSERT INTO subtitle_jobs%'") == "1":
            return
        time.sleep(.05)
    raise AssertionError("fixture startup observation barrier not reached")


def start_c(root, env, db, x, token, tag=""):
    t, w, j = x["ids"]
    return b64.trace_process(root, env, "fresh-c-" + j + tag,
        [str(BINARY), "fixture-start-fresh-log", db, t, w, j, token, "2",
         x["op"], str(root), "SYNTHETIC_SUBTITLE_FRESH_LOG_V1"])


def finish_c(instance, pg, expected, boundary=False):
    try:
        assert instance[0].wait(timeout=40) == expected
    finally:
        wire.stop(instance)
        b64.checked_trace(instance, pg.socket, require_pg=not boundary)


def run_c(root, env, pg, db, x, token, expected=0, tag="", boundary=False):
    finish_c(start_c(root, env, db, x, token, tag), pg, expected, boundary)


def barrier(j):
    sql(f"""CREATE FUNCTION fixture_b65_header_barrier() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN IF NEW.id='{j}' THEN PERFORM pg_sleep(8); END IF; RETURN NEW; END $$;
      CREATE TRIGGER fixture_b65_header_barrier BEFORE INSERT ON subtitle_jobs
        FOR EACH ROW EXECUTE FUNCTION fixture_b65_header_barrier()""")


def drop_barrier():
    sql("DROP TRIGGER fixture_b65_header_barrier ON subtitle_jobs; DROP FUNCTION fixture_b65_header_barrier()")


def observe_rust(root, env, pg, x):
    t, w, j = x["ids"]
    barrier(j)
    instance = b64.trace_process(root, env, "fresh-rust-" + j,
        [str(f.RUST), "trial-worker", "--task", t, "--workflow", w])
    try:
        wait_sleep()
        assert (root / x["log"]).read_bytes() == header(x)
        no_registration(x); no_mirror(x)
        observed = (root / x["log"]).read_bytes()
        for _ in range(200):
            if sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'") == "succeeded":
                break
            assert instance[0].poll() is None
            time.sleep(.1)
        else:
            raise AssertionError("original scoped trial did not finish")
        assert sql(f"SELECT state FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'") == "pending"
        return observed, new.capture(x)
    finally:
        wire.stop(instance)
        b64.checked_trace(instance, pg.socket)
        drop_barrier()


def cases(root, env, pg, db):
    setting("subtitle.auto_profile", new.old.PROFILE)
    setting("subtitle.asr", {}); setting("subtitle.translate", {})
    setting("workflow.global_pause", {"paused": False})
    b64.setup_capture()
    r, c = fixture(root), fixture(root)
    observed, rust_capture = observe_rust(root, env, pg, r)
    setting("workflow.global_pause", {"paused": False})
    token = claimed(c)
    run_c(root, env, pg, db, c, token)
    assert rust_capture == new.capture(c)
    assert observed.replace(r["ids"][2].encode(), b"JOB") == (root / c["log"]).read_bytes().replace(c["ids"][2].encode(), b"JOB")
    assert (root / c["log"]).read_bytes() == header(c)
    assert sql(f"SELECT state FROM vr2_jobs WHERE id='{c['ids'][2]}'") == "running"
    assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{c['ids'][1]}' AND stage='render'") == "0"
    no_registration(c)
    before = reuse.exact(c)
    run_c(root, env, pg, db, c, token, 1, "-replay")
    assert reuse.exact(c) == before and (root / c["log"]).read_bytes() == header(c)
    print("PASS actual Rust startup prefix and full mirror INSERT vs C two-transaction header/mirror; no C log registration or settlement; replay refused", flush=True)

    # Filesystem/ledger ownership negatives, all fixtures local and private.
    for mode in ("existing", "symlink", "hardlink", "directory", "parent-link", "asset", "registry", "stale", "expired"):
        x = fixture(root); lease = claimed(x, -1 if mode == "expired" else 180)
        path = root / x["log"]; foreign = root / ("foreign-" + x["ids"][2])
        foreign.write_bytes(b"unowned fixture bytes")
        if mode == "existing":
            path.write_bytes(header(x))
        elif mode == "symlink":
            path.symlink_to(foreign)
        elif mode == "hardlink":
            os.link(foreign, path)
        elif mode == "directory":
            path.mkdir()
        elif mode == "parent-link":
            path.parent.rmdir()
            unrelated = root / ("unrelated-" + x["ids"][2]); unrelated.mkdir()
            path.parent.symlink_to(unrelated, target_is_directory=True)
        elif mode == "asset":
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{r['ids'][0]}','log','{x['log']}')")
        elif mode == "registry":
            sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{x['log']}','{reuse.SHA}',{len(reuse.TEXT)},'deleting',now())")
        elif mode == "stale":
            lease = str(uuid4())
        before = reuse.exact(x)
        run_c(root, env, pg, db, x, lease, 1, "-" + mode)
        assert reuse.exact(x) == before and foreign.read_bytes() == b"unowned fixture bytes"
        no_mirror(x)
        if mode == "existing": assert path.read_bytes() == header(x)
        elif mode == "symlink": assert path.is_symlink()
        elif mode == "hardlink": assert path.stat().st_ino == foreign.stat().st_ino
        elif mode == "directory": assert path.is_dir()
        else: assert not path.exists()
        assert not (root / x["raw"]).exists()

    # Lease crosses expiry while blocked by a genuine Task row lock.
    x = fixture(root); t, _, j = x["ids"]; lease = claimed(x, 3)
    lock = subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec",pg.container,
        "psql","-U","postgres","-v","ON_ERROR_STOP=1","-q","-c",
        f"BEGIN; SELECT id FROM tasks WHERE id='{t}' FOR UPDATE; SELECT pg_sleep(5); COMMIT;"],
        env=pg.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(100):
            if sql(f"SELECT count(*) FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%{t}%'") == "1":
                break
            time.sleep(.03)
        else:
            raise AssertionError("private Task lock not held")
        run_c(root, env, pg, db, x, lease, 1, "-lock-expiry")
        assert lock.wait(timeout=10) == 0
        no_mirror(x); no_registration(x); assert not (root / x["log"]).exists()
    finally:
        if lock.poll() is None:
            lock.terminate(); lock.wait(timeout=10)

    # Header already committed; mirror INSERT/COMMIT failures retain it.
    for deferred in (False, True):
        x = fixture(root); lease = claimed(x); j = x["ids"][2]
        trigger = ("CREATE CONSTRAINT TRIGGER fixture_b65_fail AFTER INSERT ON subtitle_jobs DEFERRABLE INITIALLY DEFERRED"
                   if deferred else "CREATE TRIGGER fixture_b65_fail BEFORE INSERT ON subtitle_jobs")
        sql(f"""CREATE FUNCTION fixture_b65_fail() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.id='{j}' THEN RAISE EXCEPTION 'fixture mirror failure'; END IF; RETURN NEW; END $$;
          {trigger} FOR EACH ROW EXECUTE FUNCTION fixture_b65_fail()""")
        try:
            run_c(root, env, pg, db, x, lease, 1, "-commit" if deferred else "-insert")
            assert (root / x["log"]).read_bytes() == header(x)
            no_mirror(x); no_registration(x)
        finally:
            sql("DROP TRIGGER fixture_b65_fail ON subtitle_jobs; DROP FUNCTION fixture_b65_fail()")

    # Replace the exact same bytes at the canonical path after header commit
    # while mirror INSERT waits; inode check must abort without deleting either.
    x = fixture(root); lease = claimed(x); path = root / x["log"]
    barrier(x["ids"][2])
    instance = start_c(root, env, db, x, lease, "-inode")
    try:
        wait_sleep()
        assert path.read_bytes() == header(x)
        retained = path.with_name("owned-retained")
        path.rename(retained); path.write_bytes(header(x))
        assert path.stat().st_ino != retained.stat().st_ino
        finish_c(instance, pg, 1)
        instance = None
        assert path.read_bytes() == retained.read_bytes() == header(x)
        no_mirror(x); no_registration(x)
    finally:
        if instance is not None: wire.stop(instance)
        drop_barrier()

    # Invalid DSN and inherited PG variable are rejected before network I/O.
    x = fixture(root); lease = claimed(x); before = reuse.exact(x)
    run_c(root, env, pg, db + "&connect_timeout=1", x, lease, 2, "-extra", True)
    run_c(root, dict(env, PGAPPNAME="fixture-reject"), pg, db, x, lease, 2, "-env", True)
    run_c(root, {k:v for k,v in env.items() if k!="VIDEOROLL_B65_PRIVATE_ID"},
          pg, db, x, lease, 2, "-missing-identity", True)
    run_c(root, dict(env, VIDEOROLL_B65_PARENT_NETNS=os.readlink("/proc/self/ns/net")),
          pg, db, x, lease, 2, "-same-netns", True)
    marker = env["VIDEOROLL_B65_PRIVATE_ID"]
    wrong = ("1" if marker[0]=="0" else "0") + marker[1:]
    run_c(root, dict(env, VIDEOROLL_B65_PRIVATE_ID=wrong),
          pg, db, x, lease, 1, "-wrong-identity")
    assert reuse.exact(x) == before
    assert not list(root.rglob(".vr-new-*")) and not list(root.rglob(".checkpoint-*"))
    print("PASS scoped C guards: ownership collisions, stale/expired lease and lock wait, mirror INSERT/COMMIT rollback, changed inode, private Unix boundary; no temporary file remnants", flush=True)


def main():
    if not __debug__:
        raise RuntimeError("fixture requires assertions enabled")
    parent = os.environ.get("VIDEOROLL_B65_PARENT_NETNS", "")
    assert re.fullmatch(r"net:\[[0-9]{1,20}\]", parent)
    assert os.readlink("/proc/self/ns/net") != parent
    binaries = [f.RUST.resolve(strict=True), BINARY.resolve(strict=True)]
    assert binaries[0] != binaries[1] and all(p.is_file() and p.is_relative_to(wire.ROOT) for p in binaries)
    f.RUST = binaries[0]; globals()["BINARY"] = binaries[1]
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-tick-new-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C"}
        wire.namespace(env)
        pg = wire.PrivatePG(root, env)
        original_sh, original_container = f.sh, f.CONTAINER
        try:
            db = pg.start()
            f.CONTAINER = pg.container
            def private_sh(*args, **kwargs):
                assert not kwargs and len(args) >= 3 and args[:3] == ("docker","exec",pg.container)
                return pg.docker(*args[1:], stdout=subprocess.PIPE, text=True).stdout.strip()
            f.sh = private_sh
            marker = secrets.token_hex(32)
            sql("CREATE TABLE fixture_b65_private_identity(marker text PRIMARY KEY);"
                f"INSERT INTO fixture_b65_private_identity VALUES('{marker}')")
            run_env = dict(new.env_for(root, db), **env,
                           VIDEOROLL_B65_PARENT_NETNS=parent, VIDEOROLL_B65_PRIVATE_ID=marker)
            cases(root, run_env, pg, db)
        finally:
            f.sh, f.CONTAINER = original_sh, original_container
            pg.close()
        print("PASS private Unix PG traces, owned container removed", flush=True)


if __name__ == "__main__":
    main()
