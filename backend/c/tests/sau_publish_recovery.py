#!/usr/bin/env python3
"""One-shot C SAU publication against a disposable, networkless pgvector container.

cmake -S backend/c/tests/sau_publish_recovery -B /tmp/vr-sau15-build -G Ninja
cmake --build /tmp/vr-sau15-build --target sau_publish_fixture -j1
python3 -B backend/c/tests/sau_publish_recovery.py /tmp/vr-sau15-build/sau_publish_fixture [--step|--resume|--process]
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
from uuid import uuid4

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-worker")
import source_recovery_differential as f
from bilibili_p2_admission_differential import init


def snapshot(job):
    return json.loads(f.sql(f"""SELECT jsonb_build_array(j,i,e,t) FROM publish_jobs j
        JOIN operation_inbox i USING(operation_key) JOIN outbox_events e USING(operation_key)
        JOIN tasks t ON t.id=j.task_id WHERE j.id='{job}'"""))


def exercise_steps(root, binary, marker, seed, calls):
    # Queue multiple direct jobs. One process/pool consumes one job per call.
    # The second connection mutates only after preflight, never before claim.
    mutations = {
        "disable": "UPDATE accounts SET is_active=false WHERE id='{account}'",
        "rename": "UPDATE accounts SET name='renamed' WHERE id='{account}'",
        "credential": "UPDATE accounts SET secrets_encrypted='synthetic-replaced' WHERE id='{account}'",
        "login": """INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,request_json)
            SELECT gen_random_uuid(),'login:'||id,'pending','rust-sau-login',
                jsonb_build_object('platform',platform,'account_name',name) FROM accounts WHERE id='{account}'""",
        "generation": "UPDATE tasks SET restart_generation=restart_generation+1,error_message='new owner' WHERE id='{task}'",
        "short-lease": "UPDATE operation_inbox SET lease_until=now()+interval '20 seconds' WHERE operation_key='publish-job:{job}'",
        "metadata": "UPDATE publish_jobs SET meta_json=jsonb_set(meta_json,'{{meta,title}}','\"changed\"') WHERE id='{job}'",
        "other-login": """INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,request_json)
            SELECT gen_random_uuid(),'login:'||id,'processing','rust-sau-login',
                jsonb_build_object('platform',platform,'account_name','other') FROM accounts WHERE id='{account}'""",
        "marker-error": """CREATE FUNCTION reject_marker() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN RAISE EXCEPTION 'fixture marker write error'; END $$;
            CREATE TRIGGER reject_marker BEFORE UPDATE OF started_at ON publish_jobs
                FOR EACH ROW EXECUTE FUNCTION reject_marker()""",
    }
    queue = [(name, *seed(("douyin", "kuaishou", "xiaohongshu")[i % 3]))
             for i, name in enumerate(mutations)]
    with subprocess.Popen(["unshare", "--mount", "--net", "--", binary, marker, "step"],
                          cwd=root, env={"PATH": "/usr/bin:/bin", "HOME": str(root)},
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as child:
        def receive():
            assert select.select([child.stdout], [], [], 10)[0], "worker timeout"
            return child.stdout.readline().decode().strip()

        try:
            for name, body, job in queue:
                assert receive() == "ready " + job, name
                j, i, e, t = snapshot(job)
                assert not j["started_at"] and j["lease_owner"] == i["lease_owner"] == e["lease_owner"]
                assert i["status"] == "processing" and e["status"] == "native_running"
                f.sql(mutations[name].format(account=body["account_id"], task=body["task_id"], job=job))
                before = snapshot(job)
                child.stdin.write(b"g")
                result = receive()
                j, i, e, t = snapshot(job)
                started = name == "other-login"
                assert bool(j["started_at"]) == started and calls(job, body) == int(started), name
                if name == "marker-error":
                    assert result == "held" and snapshot(job) == before, (name, result)
                else:
                    assert result == ("settled" if started else "rejected"), (name, result)
                    assert j["state"] == i["result_json"]["status"] == ("submitted" if started else "failed")
                    assert i["status"] == "completed" and e["status"] == "native_completed"
                    assert all(r["lease_owner"] is None and r["lease_until"] is None for r in (j, i, e))
                    assert j["response_json"]["started"] == started and not j["response_json"]["receipt_verified"]
                    if name == "generation":
                        assert t == before[3] and t["error_message"] == "new owner"
                    else:
                        assert t["status"] == ("publishing" if started else "failed")
                if name == "login":
                    # Only one active browser login is permitted globally.
                    f.sql(f"""UPDATE operation_inbox SET status='completed',completed_at=now(),
                        result_json=jsonb_build_object('state','canceled')
                        WHERE operation_key='login:{body['account_id']}' AND status='pending'""")
                print("PASS", name, result, flush=True)
            assert child.wait(timeout=5) == 0
        finally:
            if child.poll() is None:
                child.kill()


def exercise_resume(seed, run, calls, expire):
    # Each invocation starts with a new process, connection pool and cancel flag.
    for mode, platform in (("step-lost", "douyin"), ("step-cancel", "kuaishou"),
                           ("step-resume", "xiaohongshu")):
        body, job = seed(platform)
        if mode == "step-resume":
            # RETURNING succeeds, then deferred failure at COMMIT. The caller
            # cannot assume a failed commit means it is safe to dispatch.
            f.sql("""CREATE FUNCTION reject_commit() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN RAISE EXCEPTION 'fixture marker commit error'; END $$;
                CREATE CONSTRAINT TRIGGER reject_commit AFTER UPDATE ON publish_jobs
                    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
                    WHEN (OLD.started_at IS NULL AND NEW.started_at IS NOT NULL)
                    EXECUTE FUNCTION reject_commit()""")
        assert run(mode) == "verify", mode
        expected_calls = int(mode != "step-resume")
        if mode == "step-cancel":
            f.sql(f"UPDATE tasks SET status='canceled', error_message='canceled locally' WHERE id='{body['task_id']}'")
        running = snapshot(job)
        j, i, e, t = running
        assert bool(j["started_at"]) == bool(expected_calls) and calls(job, body) == expected_calls
        assert (j["state"], i["status"], e["status"]) == ("submitting", "processing", "native_running")
        assert j["response_json"] is None and i["result_json"] is None
        assert j["lease_owner"] and j["lease_owner"] == i["lease_owner"] == e["lease_owner"]
        assert run("step-resume") == "idle" and snapshot(job) == running
        expire(job)
        assert run("step-resume") == "idle"
        saved = snapshot(job)
        j, i, e, parent = saved
        assert (j["state"], i["status"], e["status"]) == ("unknown", "completed", "native_completed")
        assert i["result_json"] == {"job_id": job, "status": "unknown"}
        assert j["response_json"]["receipt_verified"] is False and j["response_json"]["returncode"] is None
        assert j["started_at"] == running[0]["started_at"] and j["finished_at"] and e["delivered_at"]
        assert all(r["lease_owner"] is None and r["lease_until"] is None for r in (j, i, e))
        assert i["attempt_count"] == e["attempt_count"] == 1
        if mode == "step-cancel":
            assert parent == t and t["status"] == "canceled"
        else:
            assert parent["status"] == "publishing" and parent["error_code"] == "SOCIAL_PUBLISH_UNKNOWN"
        assert run("step-resume") == "idle" and snapshot(job) == saved and calls(job, body) == expected_calls
        print("PASS", mode, "verify -> restart -> expiry -> unknown; calls:", expected_calls, flush=True)


def exercise_process(seed, run, calls, expire):
    # These deferred changes commit with the marker, after the locked checks.
    for name, update in (
        ("account", "UPDATE accounts SET is_active=false WHERE id=NEW.account_id"),
        ("generation", "UPDATE tasks SET restart_generation=restart_generation+1 WHERE id=NEW.task_id"),
        ("canceled", "UPDATE tasks SET status='canceled' WHERE id=NEW.task_id"),
    ):
        body, job = seed("douyin")
        f.sql(f"""CREATE FUNCTION change_on_start() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN {update}; RETURN NULL; END $$;
            CREATE CONSTRAINT TRIGGER change_on_start AFTER UPDATE ON publish_jobs
                DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
                WHEN (OLD.started_at IS NULL AND NEW.started_at IS NOT NULL)
                EXECUTE FUNCTION change_on_start()""")
        assert run("step-resume") == "verify", name
        j, i, e, _ = snapshot(job)
        assert j["started_at"] and j["response_json"] is None and calls(job, body) == 0
        assert (j["state"], i["status"], e["status"]) == ("submitting", "processing", "native_running")
        f.sql("DROP TRIGGER change_on_start ON publish_jobs; DROP FUNCTION change_on_start()")
        expire(job)
        assert run("step-resume") == "idle" and calls(job, body) == 0
        assert snapshot(job)[0]["state"] == "unknown"
        print("PASS committed marker, changed", name, "-> verify; no process", flush=True)

    body, job = seed("kuaishou")
    assert run("step-process-cancel") == "held" and calls(job, body) == 0
    assert snapshot(job)[0]["started_at"] is None
    expire(job)
    assert run("step-resume") == "idle" and calls(job, body) == 0
    print("PASS local cancellation before start -> held; no process", flush=True)

    for outcome, expected_state, exit_code, timed_out in (
        ("ok", "submitted", 0, False),
        ("signal", "unknown", None, False),
        ("timeout", "unknown", None, True),
        ("no-proof", "submitting", None, False),
    ):
        body, job = seed("xiaohongshu")
        unsettled = outcome == "no-proof"
        expected = "verify" if unsettled else "settled\nidle"
        assert run("step-process-" + outcome) == expected, outcome
        j, i, e, _ = snapshot(job)
        assert j["started_at"] and j["state"] == expected_state and calls(job, body) == 1
        assert j["external_id"] is None and j["external_url"] is None
        if unsettled:
            assert j["response_json"] is None and i["result_json"] is None
            assert i["status"] == "processing" and e["status"] == "native_running"
        else:
            assert i["status"] == "completed" and i["result_json"]["status"] == expected_state
            assert e["status"] == "native_completed"
            receipt = j["response_json"]
            assert (receipt["returncode"], receipt["timed_out"], receipt["receipt_verified"]) == (exit_code, timed_out, False)
        assert run("step-resume") == "idle" and calls(job, body) == 1
        print("PASS observed", outcome, "->", expected_state, "; one process", flush=True)


def exercise(root, binary, mode):
    marker = str(uuid4())
    # bootstrap_legacy uses text for state. Use the actual legacy enum here.
    f.sql(f"""CREATE TYPE publish_state AS ENUM ('draft','submitting','submitted','published','unknown','failed');
        ALTER TABLE publish_jobs ALTER COLUMN state TYPE publish_state USING state::publish_state;
        INSERT INTO app_settings(key,value_json) VALUES('b106.synthetic.sau-publish','"{marker}"');""")
    video = root / "fixture.mp4"
    subprocess.run(["ffmpeg", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i",
                    "color=blue:s=32x32:r=1", "-frames:v", "1", "-c:v", "mpeg4", str(video)],
                   check=True, timeout=10)

    def run(mode="tick", *args, expected=0):
        proc = subprocess.run(["unshare", "--mount", "--net", "--", binary, marker, mode, *args],
                              cwd=root, env={"PATH": "/usr/bin:/bin", "HOME": str(root)},
                              text=True, capture_output=True, timeout=12)
        assert proc.returncode == expected, (mode, proc.returncode, proc.stdout, proc.stderr)
        return proc.stdout.strip()

    def admit(body, status=200):
        code, receipt = json.loads(run("admit", body["platform"], json.dumps(body)))
        assert code == status, (code, receipt)
        return receipt

    def seed(platform):
        task, account = str(uuid4()), str(uuid4())
        key = f"v2/render/{task}/fixture.mp4"
        (root / key).parent.mkdir(parents=True)
        os.link(video, root / key)
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
            VALUES('{task}','local','own','approved','rust');
            INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state)
            VALUES('{account}','{platform}','fixture-{account}','synthetic-only',true,'valid');
            INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{task}','video_final','{key}')""")
        body = dict(platform=platform, task_id=task, account_id=account,
                    video={"key": key}, meta={"title": "Fixed SAU video", "desc": "offline"})
        receipt = admit(body)
        assert receipt["state"] == "submitting" and receipt["response"] is None
        assert admit(body) == receipt
        return body, receipt["job_id"]

    def calls(job, body):
        log = root / "calls"
        return log.read_text().splitlines().count(job + " " + body["platform"]) if log.exists() else 0

    if mode == "--step":
        return exercise_steps(root, binary, marker, seed, calls)

    def expire(job):
        f.sql(";".join(f"UPDATE {table} SET lease_until=now()-interval '1 second' "
                       f"WHERE operation_key='publish-job:{job}'"
                       for table in ("publish_jobs", "operation_inbox", "outbox_events")))

    if mode == "--resume":
        return exercise_resume(seed, run, calls, expire)
    if mode == "--process":
        return exercise_process(seed, run, calls, expire)

    def terminal(body, job, state, count=1):
        saved = snapshot(job)
        j, i, e, t = saved
        assert (j["state"], i["status"], e["status"]) == (state, "completed", "native_completed"), saved
        assert j["finished_at"] and i["completed_at"] and e["delivered_at"]
        assert all(r["lease_owner"] is None and r["lease_until"] is None for r in (j, i, e))
        assert e["attempt_count"] == i["attempt_count"] == 1
        assert i["result_json"]["job_id"] == job and i["result_json"]["status"] == state
        assert e["aggregate_id"] == i["request_json"]["job_id"] == job
        assert e["operation_key"] == "publish-job:" + job
        assert j["external_id"] is None and j["external_url"] is None
        response = j["response_json"]
        assert response["driver"] == "sau" and response["runtime"] == "rust"
        assert response["receipt_verified"] is False and response["timed_out"] is False
        assert response["started"] == (state != "failed")
        assert bool(j["started_at"]) == bool(count)
        assert t["status"] == ("failed" if state == "failed" else "publishing")
        assert t["error_code"] == "SOCIAL_PUBLISH_" + ("UNVERIFIED" if state == "submitted" else state.upper())
        assert t["error_message"] == response["message"]
        if state != "failed":
            assert admit(body) == dict(job_id=job, state=state, platform=body["platform"],
                                       external_id=None, external_url=None, response=response)
            if state == "unknown":
                admit(dict(body, force_retry=True), 409)
        assert run() == run() == "idle"
        assert snapshot(job) == saved and calls(job, body) == count
        return saved

    body, job = seed("douyin")
    j, i, e, _ = snapshot(job)
    assert (j["started_at"], i["status"], e["status"]) == (None, "pending", "native_pending")
    assert calls(job, body) == 0 and run() == job
    saved = terminal(body, job, "submitted")
    assert saved[0]["response_json"]["returncode"] == 0
    print("PASS pristine pending -> submitted, unverified, one execution", flush=True)

    # Simulate an orphaned delivery acknowledgement after business settlement.
    # A normal finish commits all three writes in one transaction.
    key = "publish-job:" + job
    f.sql(f"""UPDATE outbox_events SET status='native_running',delivered_at=NULL,
        lease_owner='rust-sau-publish:{uuid4()}',lease_until=now()-interval '1 second' WHERE operation_key='{key}';
        UPDATE operation_inbox SET result_json=result_json||'{{"status":"unknown"}}' WHERE operation_key='{key}'""")
    queued, next_job = seed("xiaohongshu")
    blocked = snapshot(job)
    assert run() == "idle" and snapshot(job) == blocked and calls(next_job, queued) == 0
    f.sql(f"""UPDATE operation_inbox SET result_json=result_json||'{{"status":"submitted"}}' WHERE operation_key='{key}';
        UPDATE outbox_events SET lease_until=now()+interval '1 hour' WHERE operation_key='{key}'""")
    blocked = snapshot(job)
    assert run() == "idle" and snapshot(job) == blocked and calls(next_job, queued) == 0
    f.sql(f"UPDATE outbox_events SET lease_until=now()-interval '1 second' WHERE operation_key='{key}'")
    assert run() == next_job
    repaired = terminal(body, job, "submitted")
    assert all(saved[k] == repaired[k] for k in (0, 1, 3))
    terminal(queued, next_job, "submitted")
    print("PASS exact terminal agreement + expiry repairs only outbox, next job proceeds", flush=True)

    # A pristine delivery for a terminal job only closes the two delivery
    # records. It cannot promote the business outcome or invoke the browser.
    f.sql(f"""UPDATE outbox_events SET status='native_pending',attempt_count=0,delivered_at=NULL
            WHERE operation_key='{key}';
        UPDATE operation_inbox SET status='pending',attempt_count=0,result_json=NULL,completed_at=NULL
            WHERE operation_key='{key}'""")
    assert run() == "ack" and run() == "idle" and calls(job, body) == 1
    j, i, e, t = snapshot(job)
    assert (j, t) == (saved[0], saved[3]) and i["status"] == "completed" and e["status"] == "native_completed"
    assert i["result_json"] == {"status": "submitted", "job_id": job}
    assert i["attempt_count"] == e["attempt_count"] == 0
    print("PASS pending delivery of terminal job acknowledged without execution", flush=True)

    # Apparent pending work with a pre-existing start marker is never runnable.
    held, held_job = seed("douyin")
    f.sql(f"UPDATE publish_jobs SET started_at=now() WHERE id='{held_job}'")
    held_snapshot = snapshot(held_job)
    assert run() == "idle" and snapshot(held_job) == held_snapshot

    body, job = seed("kuaishou")
    run("crash-started", expected=-signal.SIGKILL)
    j, i, e, _ = snapshot(job)
    assert j["started_at"] and j["state"] == "submitting" and j["response_json"] is None
    assert i["status"] == "processing" and e["status"] == "native_running"
    assert j["lease_owner"] == i["lease_owner"] == e["lease_owner"] and calls(job, body) == 1
    assert admit(body)["job_id"] == job and calls(job, body) == 1
    key = "publish-job:" + job
    f.sql(f"""UPDATE publish_jobs SET lease_until=now()-interval '1 second',upload_progress=37,
        response_json='{{"prior":"preserve","started":true}}' WHERE id='{job}';
        UPDATE outbox_events SET lease_until=now()-interval '1 second' WHERE operation_key='{key}';
        UPDATE operation_inbox SET result_json='{{"progress":"preserve"}}' WHERE operation_key='{key}'""")
    partial = snapshot(job)
    assert run() == "idle" and snapshot(job) == partial and calls(job, body) == 1
    f.sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE operation_key='{key}'")
    # Hold the first finish long enough for the other scans to see the old
    # leases and then lose the race at the locked recheck.
    f.sql("""CREATE FUNCTION slow_finish() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN PERFORM pg_sleep(0.4); RETURN NEW; END $$;
        CREATE TRIGGER slow_finish BEFORE UPDATE OF state ON publish_jobs
            FOR EACH ROW EXECUTE FUNCTION slow_finish()""")
    with ThreadPoolExecutor(4) as pool:
        assert list(pool.map(lambda _: run(), range(4))) == ["idle"] * 4
    f.sql("DROP TRIGGER slow_finish ON publish_jobs; DROP FUNCTION slow_finish()")
    j, i, _, _ = terminal(body, job, "unknown")
    assert j["upload_progress"] == 37 and j["response_json"]["previous_response"] == partial[0]["response_json"]
    assert i["result_json"]["previous_result"] == partial[1]["result_json"]
    assert j["response_json"]["returncode"] is None
    assert j["response_json"]["message"] == "SAU worker lease expired; verify platform before retry"
    print("PASS SIGKILL after mock submission, live inbox held, concurrent recovery -> unknown, one call", flush=True)

    body, job = seed("xiaohongshu")
    assert run("nonzero") == job
    assert terminal(body, job, "unknown")[0]["response_json"]["returncode"] == 1
    body, job = seed("douyin")
    assert run("rotate") == job
    terminal(body, job, "failed", 0)
    body, job = seed("kuaishou")
    f.sql(f"UPDATE accounts SET check_state='invalid' WHERE id='{body['account_id']}'")
    assert run() == job
    terminal(body, job, "failed", 0)
    print("PASS nonzero exit -> unknown, rotated or invalid account -> failed before start", flush=True)

    body, job = seed("douyin")
    run("crash-claimed", expected=-signal.SIGKILL)
    expire(job)
    assert run() == "idle"
    j, _, _, _ = terminal(body, job, "unknown", 0)
    assert j["started_at"] is None and j["response_json"]["started"] is True
    print("PASS expired in-flight claim without started_at -> unknown, zero calls", flush=True)

    body, job = seed("xiaohongshu")
    run("crash-started", expected=-signal.SIGKILL)
    expire(job)
    before = snapshot(job)
    assert before[0]["response_json"] is None and before[1]["result_json"] is None
    # Inject a failure in the last ledger write. Earlier writes must roll back.
    f.sql("""CREATE FUNCTION reject_ack() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'fixture rejected ack'; END $$;
        CREATE TRIGGER reject_ack BEFORE UPDATE OF status ON outbox_events
            FOR EACH ROW EXECUTE FUNCTION reject_ack()""")
    run(expected=1)
    assert snapshot(job) == before and calls(job, body) == 1
    f.sql("DROP TRIGGER reject_ack ON outbox_events; DROP FUNCTION reject_ack()")
    assert run() == "idle"
    j, i, _, _ = terminal(body, job, "unknown")
    assert "previous_response" not in j["response_json"] and "previous_result" not in i["result_json"]
    assert j["response_json"]["returncode"] is None
    print("PASS no receipt, outbox failure rolls back all ledgers, recovery -> unknown, one call", flush=True)

    body, job = seed("douyin")
    run("crash-started", expected=-signal.SIGKILL)
    expire(job)
    # Older malformed running deliveries must remain untouched without hiding
    # this job behind the 32-row recovery limit. They still block new claims.
    f.sql(f"""WITH bad AS (SELECT gen_random_uuid() AS id FROM generate_series(1,32)),
        jobs AS (INSERT INTO publish_jobs(id,task_id,platform,state,operation_key,lease_owner,lease_until)
            SELECT b.id,j.task_id,j.platform,'submitting','publish-job:'||b.id,j.lease_owner,now()-interval '1 hour'
            FROM bad b CROSS JOIN publish_jobs j WHERE j.id='{job}' RETURNING *),
        inbox AS (INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,request_json,lease_owner,lease_until)
            SELECT gen_random_uuid(),operation_key,'processing','rust-sau-publish',jsonb_build_object('job_id',id),
                   lease_owner,lease_until FROM jobs)
        INSERT INTO outbox_events(id,operation_key,status,task_name,event_type,aggregate_type,aggregate_id,lease_owner,lease_until)
            SELECT gen_random_uuid(),operation_key,'native_running','social_publisher.process_job','publish.dispatch',
                   'publish_job',id,lease_owner,lease_until FROM jobs""")
    assert run() == "idle"
    terminal(body, job, "unknown")
    assert f.sql("SELECT count(*) FROM outbox_events WHERE status='native_running'") == "32"
    assert snapshot(held_job) == held_snapshot and calls(held_job, held) == 0
    print("PASS 32 malformed deliveries held without starving expired recovery", flush=True)


def main():
    if sys.argv[2:] not in ([], ["--step"], ["--resume"], ["--process"]):
        raise SystemExit("expected fixture binary and optional --step, --resume, or --process")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-sau-recovery-", dir="/tmp") as temp:
        root = Path(temp)
        try:
            init(root)
            exercise(root, binary, sys.argv[2] if len(sys.argv) == 3 else None)
        finally:
            if f.created:
                f.sh("docker", "rm", "-f", "-v", f.CONTAINER)


if __name__ == "__main__":
    main()
