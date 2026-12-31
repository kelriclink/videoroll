#!/usr/bin/env python3
"""Actual C worker startup with synthetic leases on a private PostgreSQL 18."""
import argparse
from contextlib import contextmanager
import http.client
import json
from pathlib import Path
import socket
import subprocess
import tempfile
from urllib.parse import quote
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import wait_for


ROLE = "worker-maintenance-with-reboot-recovery"
ONE_SHOT = "worker-reboot-recovery-tick"
MAINTENANCE = "expired subtitle requeue: 1"
SKIPPED = "previous-boot recovery skipped: remote worker topology"
HOST = Path("/etc/hostname").read_text().strip()
BOOT = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
OLD = str(uuid4())
LIVE = "2099-01-01T00:00:00Z"
EXPIRED = "2001-01-01T00:00:00Z"


def seed(db, *, stage="subtitle", status="running", until=LIVE, boot=OLD, host=HOST):
    task, flow, job, token = (str(uuid4()) for _ in range(4))
    db.sql(f"""
      INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
        VALUES ('{task}','local','own','created','rust',100);
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
        VALUES ('{flow}','{task}',1,'running','{stage}');
      INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,
        generation,attempt_count,max_attempts,lease_owner,lease_token,lease_until,heartbeat_at,runtime_engine,available_at)
        VALUES ('{job}','startup-test:{job}','{status}','{{}}','{flow}','{task}','{stage}',
          1,2,5,'fixture-old-owner','{token}','{until}','{EXPIRED}','rust-v2',now());
    """)
    if host is not None:
        # A NULL boot key deliberately leaves the previous boot unknown.
        details = json.dumps({"host": host, "boot_id": boot, "lease_token": token}).replace("'", "''")
        db.sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
          VALUES (gen_random_uuid(),'{flow}','{job}','job.claimed','{details}'::jsonb)""")
    return job


def snapshot(db, job):
    return json.loads(db.sql(f"""SELECT jsonb_build_object(
      'job',to_jsonb(j),
      'mirror',(SELECT to_jsonb(s) FROM subtitle_jobs s WHERE s.id=j.id),
      'events',(SELECT jsonb_agg(jsonb_build_array(kind,details) ORDER BY created_at,id)
                 FROM workflow_events WHERE job_id=j.id))
      FROM operation_inbox j WHERE j.id='{job}'"""))


def assert_refund(db, job, before):
    after = snapshot(db, job)
    want = dict(before["job"], status="pending", attempt_count=1,
                lease_owner=None, lease_token=None, lease_until=None,
                available_at=after["job"]["available_at"], updated_at=after["job"]["updated_at"])
    assert after["job"] == want, after
    assert after["events"] == before["events"] + [
        ["job.reboot_recovered", {"stage": want["stage"], "reason": "previous host boot ended"}]
    ], after
    return after


@contextmanager
def resident(binary, command, env, log):
    with log.open("wb") as stream, subprocess.Popen(
        [str(binary), command], env=env, stdout=stream, stderr=stream,
    ) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
                    raise
    if command != "api":
        assert process.returncode == 0, log.read_text()


def invoke(binary, command, env):
    return subprocess.run([str(binary), command], env=env, text=True, capture_output=True, timeout=15)


def api_ready(port):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
    try:
        conn.request("GET", "/health")
        return conn.getresponse().status == 200
    except (OSError, http.client.HTTPException):
        return False
    finally:
        conn.close()


def mirror_recovery(db, binary, env, log):
    matching, unrelated, stale = (seed(db) for _ in range(3))
    # The first periodic requeue must not undo the reboot hold, even if
    # the main lease has expired. An ordinary row proves that tick ran.
    foreign = seed(db, until=EXPIRED)
    ordinary = seed(db, until=EXPIRED, host=None)
    # A replacement claim has no previous-boot evidence for its new token.
    # Even a matching mirror must not be cleared on the old event's authority.
    db.sql(f"""
      UPDATE operation_inbox SET lease_token=gen_random_uuid() WHERE id='{stale}';
      INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at,updated_at)
        SELECT id,task_id,'running',
          CASE WHEN id='{unrelated}' THEN 'unrelated-key' ELSE operation_key END,
          CASE WHEN id='{unrelated}' THEN 'other-live-worker'
               WHEN id='{foreign}' THEN lease_owner ELSE lease_token::text END,
          now()+interval '1 hour',now(),now()
        FROM operation_inbox WHERE id IN ('{matching}','{foreign}','{unrelated}','{stale}');
    """)
    before = {j: snapshot(db, j) for j in (matching, foreign, unrelated, stale)}
    with resident(binary, ROLE, env, log) as proc:
        wait_for(proc, log, lambda: snapshot(db, ordinary)['job']['status'] == 'pending')
        assert 'previous-boot recovery: 1' in log.read_text()
        recovered = assert_refund(db, matching, before[matching])
        mirror = recovered['mirror']
        assert mirror == dict(before[matching]['mirror'], status='queued', lease_owner=None,
                              lease_until=None, heartbeat_at=None, updated_at=mirror['updated_at'])
        assert snapshot(db, stale) == before[stale]
        for job in (foreign, unrelated):
            prev = before[job]
            event = ['job.reboot_held', {'stage': 'subtitle', 'reason': 'subtitle mirror ownership conflict',
                                         'lease_token': prev['job']['lease_token']}]
            assert snapshot(db, job) == dict(prev, events=prev['events'] + [event]), job
        after = {j: snapshot(db, j) for j in before}
    with resident(binary, ROLE, env, log) as proc:
        wait_for(proc, log, lambda: 'previous-boot recovery: 0' in log.read_text())
        assert {j: snapshot(db, j) for j in before} == after
    print('PASS startup resets only token-owned subtitle mirrors, preserves live foreign leases and stale claims, audits once', flush=True)


def exercise(db, binary):
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
              VIDEOROLL_V2_STORAGE_ROOT=str(db.root))
    log = db.root / "worker.log"
    assert int(db.sql("SHOW server_version_num")) // 10000 == 18
    expired = seed(db, until=EXPIRED)
    live = seed(db, stage="download")
    previous = {job: snapshot(db, job) for job in (expired, live)}
    held = (seed(db, boot=None), seed(db, boot=BOOT), seed(db, host=None),
            seed(db, host="another-host"), seed(db, stage="publish", status="unknown"))
    held_before = {job: snapshot(db, job) for job in held}

    # The overlapping expired subtitle would lose the reboot refund if periodic
    # maintenance ran first. Delay the first usable connection as well.
    alias = db.root / "db-ready"
    private_uri = db.db.rsplit("=", 1)[0] + "="
    delayed = dict(env, DATABASE_URL=private_uri + quote(str(alias), safe=""),
                   VIDEOROLL_V2_WORKER_GATEWAY=" \u3000\u0085 ")
    with resident(binary, ROLE, delayed, log) as proc:
        wait_for(proc, log, lambda: "worker maintenance setup:" in log.read_text())
        assert all(snapshot(db, job) == previous[job] for job in previous)
        ordinary = seed(db, until=EXPIRED, host=None)
        alias.symlink_to(db.sock, target_is_directory=True)
        wait_for(proc, log, lambda: MAINTENANCE in log.read_text())
        text = log.read_text()
        assert text.count("previous-boot recovery: 2") == 1 and text.index(
            "previous-boot recovery: 2") < text.index(MAINTENANCE), text
        assert snapshot(db, ordinary)["job"]["attempt_count"] == 2
        recovered = {job: assert_refund(db, job, previous[job]) for job in previous}
        assert {job: snapshot(db, job) for job in held} == held_before
    with resident(binary, ROLE, env, log) as proc:
        wait_for(proc, log, lambda: "previous-boot recovery: 0" in log.read_text())
        assert {job: snapshot(db, job) for job in recovered} == recovered
    print("PASS startup awaits usable PG, recovers before maintenance, holds unknown/current/foreign evidence; restart is idempotent", flush=True)

    gated = seed(db, stage="download")
    gated_before = snapshot(db, gated)
    for override in ({"VIDEOROLL_V2_REMOTE_RENDER": "true"},
                     {"VIDEOROLL_V2_WORKER_GATEWAY": "http://127.0.0.1:1"}):
        ordinary = seed(db, until=EXPIRED, host=None)
        with resident(binary, ROLE, dict(env, **override), log) as proc:
            wait_for(proc, log, lambda: MAINTENANCE in log.read_text())
            assert SKIPPED in log.read_text()
            assert snapshot(db, gated) == gated_before
            assert snapshot(db, ordinary)["job"]["status"] == "pending"
        # The explicit one-shot still short-circuits before trying the DB.
        unavailable = private_uri + quote(str(db.root / "never-ready"), safe="")
        result = invoke(binary, ONE_SHOT, dict(env, DATABASE_URL=unavailable, **override))
        assert result.returncode == 0 and result.stdout.strip() == SKIPPED, result

    ordinary = seed(db, until=EXPIRED, host=None)
    with resident(binary, "worker-maintenance", env, log) as proc:
        wait_for(proc, log, lambda: MAINTENANCE in log.read_text())
        assert "previous-boot recovery" not in log.read_text()
        assert snapshot(db, gated) == gated_before
        assert snapshot(db, ordinary)["job"]["status"] == "pending"
    tick = invoke(binary, "worker-maintenance-tick", env)
    assert tick.returncode == 0 and "previous-boot recovery" not in tick.stdout + tick.stderr, tick
    assert snapshot(db, gated) == gated_before
    # A fresh network namespace owns this loopback, with no host routes.
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    api_env = dict(env, VIDEOROLL_V2_BIND=f"127.0.0.1:{port}", INTERNAL_API_SECRET=db.secret)
    with resident(binary, "api", api_env, log) as proc:
        wait_for(proc, log, lambda: api_ready(port))
        assert "previous-boot recovery" not in log.read_text()
        assert snapshot(db, gated) == gated_before
    print("PASS renderer and gateway skip recovery only; original maintenance, tick, and API never run it", flush=True)

    # The only eligible startup row now is gated. SQL rolls back its state
    # update if the reboot event fails; regular ticks must not replay it.
    db.sql(f"""CREATE FUNCTION fixture_reject_reboot() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN RAISE EXCEPTION 'fixture reboot event failure'; END $$;
      CREATE TRIGGER fixture_reject_reboot BEFORE INSERT ON workflow_events
        FOR EACH ROW WHEN (NEW.job_id='{gated}'::uuid AND NEW.kind='job.reboot_recovered')
        EXECUTE FUNCTION fixture_reject_reboot()""")
    result = invoke(binary, ONE_SHOT, env)
    assert result.returncode == 1 and "previous-boot recovery:" in result.stderr, result
    assert snapshot(db, gated) == gated_before
    ordinary = seed(db, until=EXPIRED, host=None)
    with resident(binary, ROLE, env, log) as proc:
        wait_for(proc, log, lambda: MAINTENANCE in log.read_text())
        text = log.read_text()
        assert "previous-boot recovery:" in text
        assert text.index("previous-boot recovery:") < text.index(MAINTENANCE), text
        assert snapshot(db, gated) == gated_before
        assert snapshot(db, ordinary)["job"]["status"] == "pending"
        db.sql("DROP TRIGGER fixture_reject_reboot ON workflow_events; DROP FUNCTION fixture_reject_reboot()")
        ordinary = seed(db, until=EXPIRED, host=None)
        wait_for(proc, log, lambda: log.read_text().count(MAINTENANCE) == 2, timeout=75)
        assert log.read_text().count("previous-boot recovery:") == 1
        assert snapshot(db, gated) == gated_before
        assert snapshot(db, ordinary)["job"]["status"] == "pending"
    with resident(binary, ROLE, env, log) as proc:
        wait_for(proc, log, lambda: "previous-boot recovery: 1" in log.read_text())
        assert_refund(db, gated, gated_before)
        assert {job: snapshot(db, job) for job in held} == held_before
    explicit = seed(db, stage="download")
    explicit_before = snapshot(db, explicit)
    result = invoke(binary, ONE_SHOT, env)
    assert result.returncode == 0 and result.stdout.strip() == "previous-boot recovery: 1", result
    explicit_after = assert_refund(db, explicit, explicit_before)
    result = invoke(binary, ONE_SHOT, env)
    assert result.returncode == 0 and result.stdout.strip() == "previous-boot recovery: 0", result
    assert snapshot(db, explicit) == explicit_after
    assert db.sql("SELECT count(*) FROM assets") == "0"
    assert db.sql("SELECT count(*) FROM workflow_events WHERE kind='job.reboot_recovered'") == "4"
    print("PASS failed refund rolls back, next regular tick does not replay, restart recovers once; one-shot contract retained", flush=True)
    mirror_recovery(db, binary, env, log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    assert HOST and BOOT and OLD != BOOT
    with tempfile.TemporaryDirectory(prefix="vr-reboot-start-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        db = Fixture(root, env)
        try:
            db.init()
            exercise(db, args.c.resolve(strict=True))
        finally:
            db.close()


if __name__ == "__main__":
    main()
