#!/usr/bin/env python3
"""One-shot synthetic historical subtitle Worker lifecycle, real Rust vs C.

Run only in a fresh loopback-only network namespace, with exact-base binaries.
No fake mirror-start trigger, raw-media file, provider/model, or render worker.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

import canonical_import_presets_wire as wire
import source_recovery_differential as f
import native_subtitle_reuse_differential as reuse
import native_subtitle_new_start_differential as new
import native_subtitle_trace_differential as trace
from native_subtitle_lease_differential import BINARY, sql, setting, signature


def trace_process(root, env, label, argv):
    trace_path = root / ("process-" + label)
    log = (root / ("log-" + label)).open("wb")
    try:
        proc = subprocess.Popen(
            ["strace", "-ff", "-qq", "-s", "4096", "-e",
             "trace=execve,execveat,connect,openat,openat2", "-o",
             str(trace_path), *argv],
            env=env, stdout=log, stderr=log, start_new_session=True)
    except BaseException:
        log.close()
        raise
    return proc, log, None, trace_path, argv


def checked_trace(instance, socket_dir, require_pg=True):
    _, _, _, prefix, _ = instance
    lines = [line for path in sorted(prefix.parent.glob(prefix.name + ".*"))
             for line in path.read_text().splitlines()]
    assert lines, "missing process trace"
    assert not any("unread-source.mp4" in line
                   for line in lines if "openat(" in line or "openat2(" in line)
    if require_pg:
        wire.trace_check(instance, socket_dir)
    else:
        assert not any("connect(" in line for line in lines), "invalid boundary reached connect"


def run_rust(root, env, pg, x):
    t, w, j = x["ids"]
    instance = trace_process(root, env, "rust-" + j,
                             [str(f.RUST), "trial-worker", "--task", t, "--workflow", w])
    proc = instance[0]
    try:
        for _ in range(150):
            if sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'") == "succeeded":
                break
            assert proc.poll() is None, "Rust trial worker exited before settlement"
            time.sleep(.1)
        else:
            raise AssertionError("Rust trial did not reach historical completion")
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'") == "true"
        assert sql(f"SELECT state FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'") == "pending"
        return reuse.snap(x)
    finally:
        wire.stop(instance)
        checked_trace(instance, pg.socket)


def run_c(root, env, pg, db, x, *, expected=0, tag="", boundary=False):
    t, w, j = x["ids"]
    instance = trace_process(root, env, "c-" + j + tag,
                             [str(BINARY), "fixture-tick-new", db, t, w, str(root),
                              "SYNTHETIC_SUBTITLE_FIXTURE_V1", x["prior"], x["key"]])
    proc = instance[0]
    try:
        assert proc.wait(timeout=40) == expected
    finally:
        wire.stop(instance)
        checked_trace(instance, pg.socket, require_pg=not boundary)
    # The test driver prints only its scoped result; do not emit arbitrary logs.
    if expected == 0:
        return json.loads((root / ("log-c-" + j + tag)).read_text())


def setup_capture():
    # Observational startup trigger: inserts a projection into a dedicated
    # fixture table; it never creates or changes subtitle_jobs itself.
    sql("""CREATE TABLE fixture_new_start_capture(serial bigserial,job_id uuid,snapshot jsonb);
      CREATE FUNCTION fixture_capture_new_start() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN IF NEW.status::text='running' THEN
        INSERT INTO fixture_new_start_capture(job_id,snapshot)
        SELECT NEW.id,jsonb_build_object('status',NEW.status,'progress',NEW.progress,'request',NEW.request_json,
          'logs',NEW.logs_key,'error',NEW.error_message,'same_task',NEW.task_id=j.task_id,
          'same_operation',NEW.operation_key=j.operation_key,'same_token',NEW.lease_owner=j.lease_token::text,
          'same_lease',NEW.lease_until=j.lease_until,'heartbeat',NEW.heartbeat_at IS NOT NULL,
          'created_exact',NEW.created_at=j.created_at,'updated',NEW.updated_at>=NEW.created_at,
          'attempts',j.attempts,'native_state',j.state,'generation',j.generation,'result',j.result)
        FROM vr2_jobs j WHERE j.id=NEW.id;
      END IF; RETURN NEW; END $$;
      CREATE TRIGGER fixture_capture_new_start AFTER INSERT ON subtitle_jobs
        FOR EACH ROW EXECUTE FUNCTION fixture_capture_new_start();

      CREATE FUNCTION fixture_trial_trace() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN IF NEW.kind='job.claimed' THEN
        UPDATE translation_agent_runs SET lease_owner=NEW.details->>'lease_token'
          WHERE lease_owner='arm' AND task_id=(SELECT task_id FROM vr2_jobs WHERE id=NEW.job_id);
      ELSIF NEW.kind='job.succeeded' AND EXISTS(SELECT 1 FROM vr2_jobs WHERE id=NEW.job_id AND stage='subtitle') THEN
        UPDATE app_settings SET value_json='{"paused":true}' WHERE key='workflow.global_pause';
      END IF; RETURN NEW; END $$;
      CREATE TRIGGER fixture_trial_trace AFTER INSERT ON workflow_events
        FOR EACH ROW EXECUTE FUNCTION fixture_trial_trace()""")


def arm(x):
    traces = trace.fixture(x["ids"])
    return traces, {k: trace.state(v) for k, v in traces.items()}


def token(x):
    return sql(f"SELECT details->>'lease_token' FROM workflow_events WHERE job_id='{x['ids'][2]}' AND kind='job.claimed'")


def prove_ledger(x):
    t, _, j = x["ids"]
    assert not (x["root"] / x["raw"]).exists()
    for key in (x["key"], x["log"]):
        assert (x["root"] / key).read_bytes() == reuse.TEXT
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{t}' AND storage_key='{key}'"
                   f" AND sha256='{reuse.SHA}' AND size_bytes={len(reuse.TEXT)}") == "1"
    assert sql(f"SELECT count(*) FROM fixture_new_start_capture WHERE job_id='{j}'") == "1"


def run_cases(root, env, pg, db):
    setting("subtitle.auto_profile", new.old.PROFILE)
    setting("subtitle.asr", {})
    setting("subtitle.translate", {})
    setup_capture()
    setting("workflow.global_pause", {"paused": False})
    r, c = new.fixture(root), new.fixture(root)
    rt, rp = arm(r)
    ct, cp = arm(c)
    rr = run_rust(root, env, pg, r)
    setting("workflow.global_pause", {"paused": False})
    result = run_c(root, env, pg, db, c)
    assert result == {"claimed": True, "settled": True}
    cc = reuse.snap(c)
    assert cc == rr
    assert new.capture(r) == new.capture(c)
    assert new.capture(c)["same_lease"] and new.capture(c)["created_exact"]
    assert signature(r["ids"]) == signature(c["ids"])
    assert trace.prove(rt, rp, token(r)) == trace.prove(ct, cp, token(c))
    for x in (r, c):
        prove_ledger(x)
    assert cc["render"] == ["pending", 0, 5, {}, "vr2:FLOW:render:2", True, True]
    assert cc["claimed"] == 1 and cc["dubbing"] == 0
    setting("workflow.global_pause", {"paused": False})
    before = reuse.exact(c)
    assert run_c(root, env, pg, db, c, tag="-repeat") == {"claimed": False, "settled": False}
    assert reuse.exact(c) == before
    print("PASS actual Rust/C synthetic claim, real new mirror INSERT, historical SRT reuse, trace and pending Render; no-op replay", flush=True)

    # Boundary negatives never reach libpq (even the valid private target).
    x = new.fixture(root)
    before = reuse.exact(x)
    run_c(root, env, pg, db + "&connect_timeout=1", x, expected=2, tag="-extra", boundary=True)
    run_c(root, dict(env, PGAPPNAME="fixture-reject"), pg, db, x, expected=2, tag="-env", boundary=True)
    assert reuse.exact(x) == before

    # Real claimed token becomes stale before first heartbeat. Only the
    # matching old trace can be interrupted; startup/settlement must not run.
    st, sp = arm(x)
    t, w, j = x["ids"]
    changed = str(uuid4())
    sql(f"""CREATE FUNCTION fixture_zz_changed_lease() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN IF NEW.kind='job.claimed' AND NEW.job_id='{j}' THEN
        UPDATE operation_inbox SET lease_token='{changed}' WHERE id=NEW.job_id;
      END IF; RETURN NEW; END $$;
      CREATE TRIGGER fixture_zz_changed_lease AFTER INSERT ON workflow_events
        FOR EACH ROW EXECUTE FUNCTION fixture_zz_changed_lease()""")
    try:
        run_c(root, env, pg, db, x, expected=1, tag="-stale")
        assert sql(f"SELECT lease_token FROM vr2_jobs WHERE id='{j}'") == changed
        assert sql(f"SELECT count(*) FROM subtitle_jobs WHERE id='{j}'") == "0"
        assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'") == "0"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.succeeded'") == "0"
        trace.prove(st, sp, token(x))
        assert (root / x["log"]).read_bytes() == reuse.TEXT
        assert (root / x["key"]).read_bytes() == reuse.TEXT
    finally:
        sql("DROP TRIGGER fixture_zz_changed_lease ON workflow_events; DROP FUNCTION fixture_zz_changed_lease()")
    print("PASS exact Unix boundary rejects extra options and inherited PG env; changed lease prevents startup/settlement", flush=True)


def main():
    if not __debug__:
        raise RuntimeError("fixture requires assertions enabled")
    # Reuse only the exact reviewed private-PG and namespace mechanism.
    # No legacy initialize() / port publication; bind only owned socket path.
    binaries = [f.RUST.resolve(strict=True), BINARY.resolve(strict=True)]
    assert binaries[0] != binaries[1] and all(p.is_file() and p.is_relative_to(wire.ROOT) for p in binaries)
    f.RUST = binaries[0]
    globals()["BINARY"] = binaries[1]
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-tick-new-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
               "HOME": str(root), "LC_ALL": "C"}
        wire.namespace(env)
        pg = wire.PrivatePG(root, env)
        original_sh, original_container = f.sh, f.CONTAINER
        try:
            db = pg.start()
            f.CONTAINER = pg.container

            # Imported fixture queries retain f.sql; restrict its only
            # subprocess operation to the exact newly created container via
            # explicit Unix Docker socket, sanitized environment, never host ports.
            def private_sh(*args, **kwargs):
                assert not kwargs and len(args) >= 3 and args[:3] == ("docker", "exec", pg.container)
                return pg.docker(*args[1:], stdout=subprocess.PIPE, text=True).stdout.strip()

            f.sh = private_sh
            run_env = dict(new.env_for(root, db), **env)
            run_cases(root, run_env, pg, db)
        finally:
            f.sh, f.CONTAINER = original_sh, original_container
            pg.close()
        print("PASS actual process traces use private PostgreSQL Unix socket only; owned container removed", flush=True)


if __name__ == "__main__":
    main()
