#!/usr/bin/env python3
"""Explicit C render receipt recovery on private PG18; no media execution."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

DATA = b"synthetic committed render; not media"
SHA = hashlib.sha256(DATA).hexdigest()


def seed(f, *, state="uploading", age=60, lease=-300, attempt=5, proof=True,
         corrupt=False, flow_state="running", wrong_ticket=False, execution=None,
         mode="burn_in"):
    e = execution or str(uuid4())
    t, w, j, a = map(str, (uuid4(), uuid4(), uuid4(), uuid4()))
    stage = "dubbing" if mode == "dub_burn_in" else "render"
    kind = "video_dubbed" if stage == "dubbing" else "video_final"
    key = f"v2/render/{t}/remote-{e}.mp4"
    ticket = str(uuid4()) if wrong_ticket else e
    asset = f"'{a}'" if proof else "NULL"
    deadline = "NULL" if lease is None else f"now()+interval '{lease} seconds'"
    spec = json.dumps({"request": {"input_key": "fixture-input",
                                   "dubbing_source_srt_key": "fixture-srt",
                                   "dubbing_model_job_id": str(uuid4())}})
    first = f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count)
          VALUES('{t}','local','own','subtitle_ready','rust',0,0);
        INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage)
          VALUES('{w}','{t}',1,'rust-v2','videoroll.rust.pipeline','{flow_state}','{stage}');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,
                                    generation,status,request_json,external_ticket)
          VALUES('{j}','render-receipt-fixture:{j}','rust-v2','{t}','{w}','{stage}',1,'awaiting','{{}}','{ticket}');
        """
    marker = ""
    if proof:
        path = f.root / key
        path.parent.mkdir(parents=True)
        path.write_bytes(b"x" * len(DATA) if corrupt else DATA)
        marker = f"""
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
              VALUES('{a}','{t}','{kind}','{key}','{SHA}',{len(DATA)});
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
              VALUES('{key}','{SHA}',{len(DATA)},'live',now()+interval '2 days');
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
              VALUES('{key}','workflow','{w}','{kind}');
            """
    f.sql(first + marker + f"""
        INSERT INTO render_executions(id,job_id,task_id,workflow_id,runtime_engine,state,mode,
              uploaded_asset_id,render_spec,lease_until,attempt,error_message,updated_at)
          VALUES('{e}','{j}','{t}','{w}','rust-v2','{state}','{mode}',{asset},'{spec}',
              {deadline},{attempt},'fixture failure',now()-interval '{age} seconds');
        """)
    return e, j, w, key


def status(f, item):
    e, j, w, _ = item
    return f.sql(f"""SELECT e.state||'|'||j.status||'|'||(e.lease_until IS NULL)::text
        FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id
        WHERE e.id='{e}'""" )


def success(f, item):
    e, j, w, key = item
    assert status(f, item) == "completed|succeeded|true"
    assert f.sql(f"""SELECT (e.output_json=j.result_json AND e.output_json->>'storage_key'='{key}'
      AND (SELECT count(*) FROM operation_inbox WHERE workflow_id='{w}' AND stage='dubbing')=1
      AND (SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' AND kind='job.succeeded')=1)::text
      FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id WHERE e.id='{e}'""") == "true"


def wait_for(fn, timeout=7):
    limit = time.monotonic() + timeout
    while time.monotonic() < limit:
        value = fn()
        if value:
            return value
        time.sleep(.04)
    raise AssertionError("private fixture observation timed out")


def exercise(f, binary, env):
    env = dict(env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root))

    def tick():
        result = subprocess.run([binary, "render-tick"], env=env, capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, result
        assert result.stdout.startswith("settled render receipts: "), result
        return result

    @contextmanager
    def resident():
        with (f.root / "worker.log").open("w+") as log:
            with subprocess.Popen([binary, "render-receipt-worker"], env=env, stdout=log, stderr=log) as process:
                try:
                    yield process
                finally:
                    if process.poll() is None:
                        process.terminate()
                        try:
                            process.wait(timeout=7)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait(timeout=3)
                    if process.returncode:
                        log.seek(0)
                        raise AssertionError(log.read())

    good = seed(f, state="paused", age=720)
    expired = seed(f, state="running", proof=False)
    active = seed(f, lease=3600)
    paused = seed(f, state="paused", flow_state="paused")
    unrelated = seed(f, wrong_ticket=True, proof=False)
    corrupt = seed(f, corrupt=True)
    canceled_slot = seed(f, state="canceled", proof=False)
    tied = [seed(f, state="queued", age=100+i) for i in range(5)]
    f.sql("UPDATE render_executions SET updated_at='2020-01-01' WHERE id IN (" +
          ",".join(f"'{v[0]}'" for v in tied) + ")")
    assert tick().stdout == "settled render receipts: 5\n"
    for item in sorted(tied)[:4]:
        success(f, item)
    assert status(f, sorted(tied)[4]) == "queued|awaiting|false"
    assert status(f, good) == "queued|awaiting|true"  # resume occurs before the bounded upload page
    assert status(f, expired) == "failed|failed|true"
    assert status(f, active) == "uploading|awaiting|false"
    assert status(f, paused) == "paused|awaiting|true"
    assert status(f, unrelated) == "uploading|awaiting|false"
    assert status(f, corrupt) == "uploading|awaiting|false"
    assert status(f, canceled_slot) == "canceled|awaiting|true"
    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(lambda _: tick(), range(3)))
    success(f, sorted(tied)[4])
    success(f, good)
    assert tick().stdout == "settled render receipts: 0\n"
    print("PASS upload ties/page limit, SHA refusal, expired/active/paused/unrelated, concurrent idempotency", flush=True)

    delayed = seed(f)
    f.sql(f"""CREATE FUNCTION receipt_reject() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN RAISE EXCEPTION 'fixture commit refused'; END $$;
      CREATE CONSTRAINT TRIGGER receipt_reject AFTER UPDATE ON operation_inbox
      DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
      WHEN (NEW.id='{delayed[1]}'::uuid AND NEW.status='succeeded') EXECUTE FUNCTION receipt_reject();""")
    assert "render receipt recovery deferred" in tick().stderr
    assert status(f, delayed) == "completed|awaiting|true"
    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{delayed[2]}'") == "0"
    f.sql("DROP TRIGGER receipt_reject ON operation_inbox")
    for damage in (b"x", b"x" * len(DATA)):
        (f.root / delayed[3]).write_bytes(damage)
        assert "render receipt recovery deferred" in tick().stderr
        assert status(f, delayed) == "completed|awaiting|true"
        assert f.sql(f"SELECT current_stage FROM pipeline_runs WHERE id='{delayed[2]}'") == "render"
    (f.root / delayed[3]).write_bytes(DATA)
    print("PASS truncated and same-size corrupt P1 refused before parent settlement", flush=True)
    start = time.monotonic()
    with resident() as p:
        wait_for(lambda: status(f, delayed) == "completed|succeeded|true", 3)
        assert time.monotonic()-start < 3
        later = seed(f)
        wait_for(lambda: status(f, later) == "completed|succeeded|true")
        assert 4.5 <= time.monotonic()-start < 7
        after = seed(f)
        p.terminate()
        assert p.wait(timeout=3) == 0
    success(f, delayed)
    success(f, later)
    assert status(f, after) == "uploading|awaiting|false"
    tick()
    print("PASS separate durable receipt and settlement, commit rollback, immediate/5s, idle SIGTERM", flush=True)

    for sleep in (1.4, 60):
        blocked = seed(f, age=900)
        second = seed(f, age=100)
        f.sql(f"""CREATE OR REPLACE FUNCTION receipt_block() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN PERFORM pg_sleep({sleep}); RETURN NEW; END $$;
          CREATE CONSTRAINT TRIGGER receipt_block AFTER UPDATE ON operation_inbox
          DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
          WHEN (NEW.id='{blocked[1]}'::uuid AND NEW.status='succeeded') EXECUTE FUNCTION receipt_block();""")
        with resident() as p:
            backend = int(wait_for(lambda: f.sql("SELECT pid FROM pg_stat_activity WHERE application_name="
                "'videoroll-c-backend' AND wait_event='PgSleep' AND query='COMMIT'")))
            stop = time.monotonic()
            p.terminate()
            assert p.wait(timeout=5) == 0
            assert time.monotonic()-stop < 4.5
            assert status(f, second) == "completed|awaiting|true"
            if sleep > 3:
                # Terminate only the identified fixture backend if PostgreSQL has not yet
                # observed the client disconnect during its in-flight COMMIT.
                f.sql(f"SELECT pg_terminate_backend({backend}, 3000)")
                assert status(f, blocked) == "completed|awaiting|true"
            else:
                success(f, blocked)
        f.sql("DROP TRIGGER receipt_block ON operation_inbox")
        tick()
        success(f, second)
        success(f, blocked)
    print("PASS graceful and hard SIGTERM during COMMIT; next unit untouched; later replay unique", flush=True)

    # The client dies before COMMIT replies, but the server is allowed to
    # finish. Neither the supervisor nor a later tick may replay the commit.
    uncertain = seed(f, age=900)
    f.sql(f"""CREATE OR REPLACE FUNCTION receipt_block() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN PERFORM pg_sleep(6); RETURN NEW; END $$;
      CREATE CONSTRAINT TRIGGER receipt_block AFTER UPDATE ON operation_inbox
      DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
      WHEN (NEW.id='{uncertain[1]}'::uuid AND NEW.status='succeeded') EXECUTE FUNCTION receipt_block();""")
    with resident() as p:
        wait_for(lambda: f.sql("SELECT pid FROM pg_stat_activity WHERE application_name="
                              "'videoroll-c-backend' AND wait_event='PgSleep' AND query='COMMIT'"))
        p.terminate()
        assert p.wait(timeout=5) == 0
        assert status(f, uncertain) == "completed|awaiting|true"
    wait_for(lambda: status(f, uncertain) == "completed|succeeded|true")
    f.sql("DROP TRIGGER receipt_block ON operation_inbox")
    assert tick().stdout == "settled render receipts: 0\n"
    success(f, uncertain)
    print("PASS commit succeeds after client is gone; durable state prevents duplicate business effects", flush=True)

    p2 = seed(f, mode="dub_burn_in")
    f.sql(f"""UPDATE render_executions SET render_spec=jsonb_set(render_spec,'{{request,input_key}}','12')
                    WHERE id='{p2[0]}'""")
    tick()
    assert status(f, p2) == "completed|awaiting|true"
    f.sql(f"""UPDATE render_executions SET render_spec=jsonb_set(render_spec,'{{request,input_key}}','"fixture-input"')
                    WHERE id='{p2[0]}'""")
    tick()
    assert status(f, p2) == "completed|succeeded|true"
    assert f.sql(f"SELECT dubbing_model_status FROM operation_inbox WHERE id='{p2[1]}'") == "succeeded"
    print("PASS P2 refuses non-string evidence and settles corrected receipt", flush=True)

    slow = seed(f, age=1200)
    f.sql(f"""CREATE TABLE receipt_grid(started_at timestamptz NOT NULL);
      CREATE FUNCTION trace_receipt_grid() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN
        IF current_query() LIKE 'WITH expired AS (SELECT id FROM render_executions%' THEN
          INSERT INTO receipt_grid VALUES(clock_timestamp());
        END IF;
        RETURN NULL;
      END $$;
      CREATE TRIGGER trace_receipt_grid AFTER UPDATE ON render_executions
        FOR EACH STATEMENT EXECUTE FUNCTION trace_receipt_grid();
      CREATE OR REPLACE FUNCTION receipt_block() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN PERFORM pg_sleep(11); RETURN NEW; END $$;
      CREATE CONSTRAINT TRIGGER receipt_block AFTER UPDATE ON operation_inbox
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
        WHEN (NEW.id='{slow[1]}'::uuid AND NEW.status='succeeded') EXECUTE FUNCTION receipt_block();""")
    with resident() as p:
        wait_for(lambda: f.sql("SELECT count(*) FROM receipt_grid") == "3", timeout=20)
        assert p.poll() is None
        deltas = f.sql("SELECT round(extract(epoch FROM started_at-min(started_at) OVER ()),1) "
                       "FROM receipt_grid ORDER BY started_at").splitlines()
        immediate, catchup, scheduled = map(float, deltas)
        assert immediate == 0 and 10.8 <= catchup < 13 and 14.5 <= scheduled < 15.8, deltas
    success(f, slow)
    print("PASS 11-second sweep overruns twice: one catch-up, then next original grid deadline", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-render-receipt-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": directory}
        namespace_check(env, args.parent_netns)
        f = Fixture(root, env)
        try:
            f.init()
            assert int(f.sql("SHOW server_version_num")) // 10000 == 18
            exercise(f, args.c.resolve(strict=True), env)
        finally:
            f.close()


if __name__ == "__main__":
    main()
