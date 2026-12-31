#!/usr/bin/env python3
"""Offline Rust → C → Rust drill for two scoped resident consumers.

Run with the cached pgvector/pgvector:pg18 image, Docker, ip and strace:
  unshare --net -- python3 -B backend/c/tests/resident_cutover_drill.py \
    --parent-netns "$(readlink /proc/self/ns/net)" --rust /path/to/Rust --c /path/to/C
No external platforms, historical adoption, production processes, or services.
"""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, ROOT, namespace_check


PUBLISH = "publish-worker"
OUTBOX = "outbox-worker"
RUST_APP = "resident-cutover-rust"
C_APP = "videoroll-c-backend"
GATES = {PUBLISH: "VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER", OUTBOX: "VIDEOROLL_V2_C_OUTBOX_WORKER"}
C_SKIP = {
    "publish": {"skipped": "automatic publishing has no enabled platform targets"},
    "cleanup": {"skipped": "no verified completed publishing batch; retain the video for review"},
}
RUST_SKIP = {stage: {"skipped": "media-only trial: retain output, no external submission"}
             for stage in C_SKIP}


def wait(label, predicate, *, proc=None, timeout=16):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        assert proc is None or proc.poll() is None, (label, proc.returncode)
        if predicate():
            return
        time.sleep(.12)
    raise AssertionError(f"timed out: {label}")


class App:
    def __init__(self, fixture, binary, label, *args, rust=False, override=None):
        self.fixture = fixture
        self.argv = [str(binary), *args]
        self.trace = fixture.root / f"{label}.trace"
        self.env = dict(fixture.env, DATABASE_URL=fixture.db,
                        VIDEOROLL_V2_STORAGE_ROOT=str(fixture.root / "storage"),
                        INTERNAL_API_SECRET=fixture.secret, VIDEOROLL_V2_INTERNAL_TOKEN=fixture.token,
                        VIDEOROLL_V2_STANDALONE="true", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",
                        VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false", VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",
                        VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false", VIDEOROLL_V2_SOURCE_SCANNER="false",
                        VIDEOROLL_V2_REMOTE_RENDER="false", VIDEOROLL_V2_YT_DLP="/bin/false")
        if rust:
            self.env["DATABASE_URL"] += "&application_name=" + RUST_APP
        else:
            self.env.update({gate: "true" for gate in GATES.values()})
        self.env.update(override or {})
        # -D keeps the tracee the direct child so signals and wait status refer to VideoRoll.
        self.cmd = ["strace", "-D", "-f", "-qq", "-s", "512", "-e", "trace=execve,execveat,connect",
                    "-o", str(self.trace), *self.argv]

    def check_trace(self, require_db=True):
        lines = self.trace.read_text().splitlines()
        execs = [line for line in lines if "execve(" in line or "execveat(" in line]
        expected = f"execve({json.dumps(self.argv[0])}, {json.dumps(self.argv)},"
        assert len(execs) == 1 and expected in execs[0] and execs[0].endswith("= 0"), execs
        socket = f'sun_path="{self.fixture.sock}/.s.PGSQL.5432"'
        connects = [line for line in lines if "connect(" in line]
        pg = [line for line in connects if "AF_UNIX" in line and socket in line]
        other = [line for line in connects if line not in pg and not ("AF_UNIX" in line and
                 'sun_path="/var/run/nscd/socket"' in line and "ENOENT" in line)]
        assert not other, "unexpected connect destination"
        assert bool(pg) is require_db, (self.argv, "unexpected private PG access")

    def run(self, expected=0, *, require_db=True):
        p = subprocess.run(self.cmd, env=self.env, cwd=self.fixture.root,
                           capture_output=True, text=True, timeout=25)
        assert p.returncode == expected, (self.argv, p.returncode, p.stdout, p.stderr)
        self.check_trace(require_db)
        return p

    @contextmanager
    def resident(self, *, stopped=0, signo=signal.SIGTERM):
        with tempfile.TemporaryFile() as log:
            proc = subprocess.Popen(self.cmd, env=self.env, cwd=self.fixture.root, stdout=log, stderr=log)
            try:
                yield proc
                assert proc.poll() is None, (self.argv, proc.returncode, "resident exited before requested stop")
            except Exception as exc:
                log.seek(0)
                exc.add_note(log.read().decode(errors="replace")[-4000:])
                raise
            finally:
                if proc.poll() is None:
                    proc.send_signal(signo)
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise
            assert proc.returncode == stopped, (self.argv, proc.returncode)
        self.check_trace()


def pause(f, paused):
    f.sql("BEGIN; SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'));"
          "INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause',"
          f"jsonb_build_object('paused',{str(paused).lower()})) "
          "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json; COMMIT")


def seed_workflow(f):
    task, flow, job = map(str, (uuid4(), uuid4(), uuid4()))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
      VALUES('{task}','local','own','rendered','rust');
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
      VALUES('{flow}','{task}',1,'running','publish',
             '{{"auto_publish":false,"auto_dub_p2":false,"auto_publish_platforms":[]}}');
      INSERT INTO operation_inbox(id,workflow_id,task_id,generation,stage,operation_key,status,request_json,
                                  attempt_count,max_attempts,runtime_engine)
      SELECT id,'{flow}','{task}',1,stage,'vr2:{flow}:'||stage||':1',status,'{{}}',attempts,1,'rust-v2'
      FROM (VALUES (gen_random_uuid(),'render','succeeded',1),(gen_random_uuid(),'dubbing','succeeded',1),
                   ('{job}'::uuid,'publish','pending',0)) v(id,stage,status,attempts);""")
    return task, flow


def notification(f):
    task, batch, event, job, flow = map(str, (uuid4(), uuid4(), uuid4(), uuid4(), uuid4()))
    key = f"workflow-publish-finished:{batch}:succeeded"
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
      VALUES('{task}','local','own','canceled','rust');
      INSERT INTO publish_batches(id,task_id,state) VALUES('{batch}','{task}','succeeded');
      INSERT INTO publish_jobs(id,task_id,batch_id,platform,state)
      VALUES('{job}','{task}','{batch}','bilibili','failed');
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
      VALUES('{flow}','{task}',1,'canceled','publish',jsonb_build_object('bilibili_auto_job_id','{job}'));
      INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)
      VALUES('{event}','workflow.publish.finished','publish_batch','{batch}','rust.publish.batch_finished',
             jsonb_build_object('args',jsonb_build_array('{batch}','succeeded','{task}')),'{key}','native_pending');""")
    return event, key, flow


def pending(f, flow):
    return f.sql(f"SELECT state||'|'||attempts FROM vr2_jobs WHERE workflow_id='{flow}' "
                 "AND stage IN ('publish','cleanup') ORDER BY stage") == "pending|0"


def settled(f, task, flow, outcomes):
    assert f.sql(f"SELECT state||'|'||current_stage FROM vr2_workflows WHERE id='{flow}'") == "succeeded|cleanup"
    assert json.loads(f.sql(f"SELECT jsonb_object_agg(stage,result) FROM vr2_jobs WHERE workflow_id='{flow}' "
                            "AND stage IN ('publish','cleanup') AND state='succeeded' AND attempts=1")) == outcomes
    assert f.sql(f"SELECT kind||'|'||count(*) FROM workflow_events WHERE workflow_id='{flow}' "
                 "GROUP BY kind ORDER BY kind").splitlines() == [
        "job.claimed|2", "job.succeeded|2", "workflow.succeeded|1",
    ]
    assert f.sql(f"SELECT status FROM tasks WHERE id='{task}'") == "rendered"
    assert f.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "0"


def acknowledge(f, event, key, flow, attempts=1):
    assert f.sql(f"SELECT status||'|'||attempt_count||'|'||(delivered_at IS NOT NULL)::text "
                 f"FROM outbox_events WHERE id='{event}'") == f"native_completed|{attempts}|true"
    assert f.sql(f"SELECT count(*) FROM operation_inbox WHERE operation_key='{key}' "
                 "AND runtime_engine='rust-publish-batch' AND status='completed' "
                 f"AND result_json->>'workflow_id'='{flow}'") == "1"
    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' "
                 f"AND kind='publish.batch.finished' AND details->>'operation_key'='{key}'") == "1"


def seed_protected(f):
    task, job, delivery = map(str, (uuid4(), uuid4(), uuid4()))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','publishing','rust');
      INSERT INTO publish_jobs(id,task_id,platform,state,operation_key,started_at,finished_at,response_json)
        VALUES('{job}','{task}','bilibili','unknown','publish-job:{job}',now()-interval '1 day',now(),
               '{{"fixture":"uncertain","verify_platform_before_retry":true}}');
      INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status,attempt_count,
                                delivered_at,args_json) VALUES
        (gen_random_uuid(),'publish.cleanup','task','{task}','subtitle_service.cleanup_task',
         'legacy-pending:{delivery}','pending',0,NULL,'{{}}'),
        (gen_random_uuid(),'publish.dispatch','publish_job','{job}','bilibili_publisher.process_job',
         'publish-job:{job}','dispatched',1,now(),jsonb_build_object('args',jsonb_build_array('{job}')));
      INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_owner,lease_until,attempt_count,request_json)
        VALUES(gen_random_uuid(),'publish-job:{job}','python','processing','synthetic-old-lease',
               now()-interval '1 day',1,'{{"fixture":"unresolved"}}');""")
    return lambda: f.sql(f"""SELECT jsonb_build_array(
      (SELECT to_jsonb(t) FROM tasks t WHERE id='{task}'),
      (SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j WHERE task_id='{task}'),
      (SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM operation_inbox i WHERE operation_key='publish-job:{job}'),
      (SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM outbox_events e WHERE aggregate_id IN ('{task}','{job}')))
    """)


def activity(f, app, extra="true"):
    return int(f.sql(f"SELECT count(*) FROM pg_stat_activity WHERE application_name='{app}' AND ({extra})"))


def report(app):
    return json.loads(app.run(expected=1).stdout)


def snapshot(f, *tables):
    queries = [f"(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM {name} t)" for name in tables]
    return f.sql("SELECT jsonb_build_array(" + ",".join(queries) + ")")


def drill(f, rust, c):
    def rs(label, *args):
        return App(f, rust, label, *args, rust=True)

    def trial(label, task, flow):
        return rs(label, "trial-worker", "--task", task, "--workflow", flow)

    def cs(label, *args, override=None):
        return App(f, c, label, *args, override=override)

    protected = seed_protected(f)
    old = protected()
    baseline = notification(f)
    rs("baseline", "publish-batch-tick").run()
    acknowledge(f, *baseline)
    for role, gate in GATES.items():
        app = cs(role + "-off", role, override={gate: "false"})
        assert "standalone native-only mode" in app.run(expected=2, require_db=False).stderr

    committed = "state='idle' AND query='COMMIT'"
    pause(f, True)
    task, flow = seed_workflow(f)
    with trial("old-rust-paused", task, flow).resident(stopped=-signal.SIGTERM) as old_proc:
        # A committed Rust transaction is observable only after the paused scoped claim.
        wait("old Rust observes paused gate", lambda: activity(f, RUST_APP, committed) > 0, proc=old_proc)
        assert pending(f, flow) and activity(f, C_APP) == 0 and protected() == old
    wait("old Rust disconnected", lambda: activity(f, RUST_APP) == 0)
    print("PASS Rust scoped claim paused; SIGTERM and DB disconnect verified before C starts", flush=True)

    c_event = notification(f)
    with cs("c-publish", PUBLISH).resident() as publish:
        wait("C publish sees pause", lambda: activity(f, C_APP, committed) == 1, proc=publish)
        assert pending(f, flow) and activity(f, RUST_APP) == 0 and protected() == old
        with cs("c-outbox", OUTBOX).resident(signo=signal.SIGINT) as outbox:
            wait("C outbox drains its single event", lambda: f.sql(
                f"SELECT status FROM outbox_events WHERE id='{c_event[0]}'") == "native_completed", proc=outbox)
            acknowledge(f, *c_event)
            assert pending(f, flow), "workflow pause is not an outbox stop"
            assert activity(f, C_APP) == 2 and activity(f, RUST_APP) == 0
            assert f.sql("SELECT count(*) FROM outbox_events WHERE status='native_pending' "
                         "AND task_name='rust.publish.batch_finished'") == "0"
        wait("only C publish remains connected", lambda: activity(f, C_APP) == 1, proc=publish)
        # After SIGINT, a fresh same-key envelope must wait for Rust; C publish is still live.
        duplicate = str(uuid4())
        f.sql(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)
          SELECT '{duplicate}',event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,'native_pending'
          FROM outbox_events WHERE id='{c_event[0]}'""")
        pause(f, False)
        wait("C publish and cleanup settle", lambda: f.sql(
            f"SELECT state FROM vr2_workflows WHERE id='{flow}'") == "succeeded", proc=publish)
        settled(f, task, flow, C_SKIP)
        assert protected() == old
    wait("C roles disconnected", lambda: activity(f, C_APP) == 0)
    print("PASS C-only allowlist drained: two skip stages once each; one outbox receipt/notification; legacy and unknown rows unchanged", flush=True)

    # New publish work and the same-key outbox envelope remain available for rollback.
    back_task, back_flow = seed_workflow(f)
    _, decoy = seed_workflow(f)
    assert pending(f, back_flow) and pending(f, decoy) and activity(f, C_APP) == 0
    assert f.sql(f"SELECT status FROM outbox_events WHERE id='{duplicate}'") == "native_pending"

    tables = ("tasks", "pipeline_runs", "publish_jobs", "publish_batches", "operation_inbox", "outbox_events", "workflow_events")
    before = snapshot(f, *tables)
    native = report(cs("c-preflight", "standalone-preflight"))
    for group in native['outbox']['groups']:
        assert group.pop('eligibility') in {'COMPLETED','CONSUMABLE','DEFERRED','UNSUPPORTED','RECONCILE_REQUIRED'}
    assert snapshot(f, *tables) == before
    reference = report(rs("rust-preflight", "standalone-preflight"))
    assert snapshot(f, *tables) == before
    assert native == reference and not reference["ready"], (native, reference)
    assert reference["historical_blockers"]["uncertain_publications"] == 1
    assert reference["historical_blockers"]["legacy_operations"] == 1
    groups = {(row["disposition"], row["status"]): row["count"] for row in reference["outbox"]["groups"]}
    assert groups == {("native_acknowledged", "native_completed"): 2, ("native_batch_queue", "native_pending"): 1,
                      ("requires_reconciliation", "dispatched"): 1, ("legacy_unattempted", "pending"): 1}, groups
    assert protected() == old
    rs("rust-duplicate", "publish-batch-tick").run()
    acknowledge(f, duplicate, *c_event[1:], attempts=0)
    acknowledge(f, *c_event)
    trial("rust-rollback", back_task, back_flow).run()
    settled(f, back_task, back_flow, RUST_SKIP)
    settled(f, task, flow, C_SKIP)
    assert pending(f, decoy) and protected() == old
    assert activity(f, C_APP) == 0 and activity(f, RUST_APP) == 0
    print("PASS Rust reads C receipt and deduplicates replay; scoped rollback runs one task; cutover remains blocked", flush=True)


def main():
    if not __debug__:
        raise RuntimeError("this drill requires Python assertions")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--parent-netns", required=True)
    p.add_argument("--rust", type=Path, required=True)
    p.add_argument("--c", type=Path, required=True)
    a = p.parse_args()
    rust, c = a.rust.resolve(strict=True), a.c.resolve(strict=True)
    assert all(path.is_file() and os.access(path, os.X_OK) for path in (rust, c))
    with tempfile.TemporaryDirectory(prefix="vr-cutover-") as tmp:
        root = Path(tmp)
        (root / "storage").mkdir()
        env = {"PATH": PATH, "HOME": tmp, "LC_ALL": "C"}
        namespace_check(env, a.parent_netns)
        f = Fixture(root, env)
        try:
            f.init()
            assert int(f.sql("SHOW server_version_num")) // 10000 == 18
            # Fixture.init applies every real migration via psql. Record checksums for the two preflight readers.
            versions = [(int(path.name.split("_", 1)[0]), hashlib.sha384(path.read_bytes()).hexdigest())
                        for path in sorted((ROOT / "rust/migrations").glob("*.sql"))]
            assert versions
            f.sql("CREATE TABLE _sqlx_migrations(version bigint PRIMARY KEY, success boolean, checksum bytea); "
                  "INSERT INTO _sqlx_migrations VALUES " + ",".join(
                      f"({version},true,decode('{digest}','hex'))" for version, digest in versions))
            drill(f, rust, c)
        finally:
            f.close()
    print("PASS PG18 private fixture removed; app traces show only fixture DB sockets and no child exec", flush=True)


if __name__ == "__main__":
    main()
