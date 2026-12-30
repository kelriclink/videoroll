#!/usr/bin/env python3
"""Compare only task-ownership-audit on a private, offline PG18 instance."""
import argparse
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check, wire


TABLES = ("tasks", "pipeline_runs", "operation_inbox", "outbox_events", "subtitle_jobs",
          "render_jobs", "render_executions", "dubbing_jobs", "publish_batches", "publish_jobs")
BLOCKERS = ["active_workflow", "subtitle_job_unsettled", "render_job_unsettled",
            "render_execution_unsettled", "dubbing_job_unsettled", "publication_unsettled",
            "publish_batch_unsettled", "operation_unsettled", "outbox_unsettled", "task_publishing"]
NOTE = "database preflight only; file verification and stopped-runtime confirmation required for adoption"


def uid(n):
    return f"ace00000-0000-0000-0000-{n:012d}"


def snapshot(f):
    fields = [f"(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM {table} t)" for table in TABLES]
    return f.sql("SELECT md5(jsonb_build_array(" + ",".join(fields) + ")::text)")


def seed(f):
    cases = [
        # status, source, license, resume stage, publish history, blockers
        ("created", "youtube", "cc", "download", False, []),
        ("ingested", "youtube", "own", "download", False, []),
        ("created", "local", "own", None, False, []),
        ("downloaded", "url", "authorized", "subtitle", False, []),
        ("audio_extracted", "local", "own", "subtitle", False, []),
        ("asr_done", "youtube", "cc", "subtitle", False, []),
        ("translated", "local", "own", "subtitle", False, []),
        ("subtitle_ready", "local", "own", "render", False, []),
        ("subtitle_ready", "youtube", "unknown", None, False, []),
        ("publishing", "youtube", "cc", None, True, BLOCKERS),
        ("downloaded", "youtube", "own", None, True, []),
        ("translated", "local", "own", None, True, ["publication_unsettled"]),
        ("subtitle_ready", "local", "own", None, True, ["publication_unsettled"]),
        ("ingested", "youtube", "cc", None, False, ["operation_unsettled"]),
        ("downloaded", "local", "cc", None, False, ["outbox_unsettled"]),
        ("failed", "youtube", "cc", None, False, []),
        ("published", "youtube", "cc", None, False, []),
        ("rendered", "local", "cc", None, False, []),
    ]
    rows = [f"('{uid(i)}','{source}','{license_}','{status}','python')"
            for i, (status, source, license_, *_) in enumerate(cases, 1)]
    # Keep a non-Python row before the page; interleave another in the UUID gap.
    rows += [f"('{uid(0)}','local','own','publishing','rust')",
             f"('{uid(8)[:-1]}a','youtube','cc','created','rust')"]
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES {','.join(reversed(rows))};
        INSERT INTO pipeline_runs(id,task_id,workflow_name,state) VALUES
          (gen_random_uuid(),'{uid(10)}','fixture','running'), (gen_random_uuid(),'{uid(1)}','fixture','superseded');
        INSERT INTO subtitle_jobs(id,task_id,status,lease_owner,operation_key) VALUES
          (gen_random_uuid(),'{uid(10)}','completed','orphan','subtitle-key');
        INSERT INTO render_jobs(id,task_id,status) VALUES
          ('{uid(20)}','{uid(10)}','queued'), ('{uid(21)}','{uid(8)}','succeeded');
        INSERT INTO render_workers(id,worker_key,name,platform) VALUES ('{uid(22)}','fixture','fixture','fixture');
        INSERT INTO render_executions(id,render_job_id,worker_id,state,finished_at) VALUES
          (gen_random_uuid(),'{uid(20)}','{uid(22)}','succeeded',NULL),
          (gen_random_uuid(),'{uid(21)}','{uid(22)}','succeeded',now());
        INSERT INTO dubbing_jobs(id,task_id,status,lease_until) VALUES
          (gen_random_uuid(),'{uid(10)}','failed',now()-interval '1 day');
        INSERT INTO publish_jobs(id,task_id,platform,state,external_url,bvid,response_json) VALUES
          (gen_random_uuid(),'{uid(10)}','bilibili','draft',NULL,NULL,NULL),
          (gen_random_uuid(),'{uid(11)}','youtube','published','fixture-url',NULL,NULL),
          (gen_random_uuid(),'{uid(12)}','bilibili','submitted','fixture-url',NULL,NULL),
          (gen_random_uuid(),'{uid(13)}','bilibili','published',NULL,'fixture-id',
           '{{"auto_dub_p2":{{"state":"running"}}}}');
        INSERT INTO publish_batches(id,task_id,state) VALUES
          ('{uid(23)}','{uid(10)}','active'), ('{uid(24)}','{uid(4)}','partial_failed'),
          ('{uid(25)}','{uid(15)}','succeeded');
        INSERT INTO operation_inbox(id,operation_key,status,request_json,attempt_count) VALUES
          (gen_random_uuid(),'subtitle-key','processing','{{}}',1),
          (gen_random_uuid(),'youtube-download:{uid(1)}','pending','{{"task_id":"{uid(1)}"}}',0),
          (gen_random_uuid(),'youtube-download:{uid(14)}','pending','{{"task_id":"{uid(14)}"}}',1),
          (gen_random_uuid(),'delivered','completed','{{}}',1);
        INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status) VALUES
          (gen_random_uuid(),'x','render_job','{uid(20)}','x','render','pending'),
          (gen_random_uuid(),'x','task','{uid(5)}','x','delivered','dispatched'),
          (gen_random_uuid(),'x','task','not-a-uuid','x','hidden','pending'),
          (gen_random_uuid(),'x','publish_batch','{uid(24)}','subtitle_service.cleanup_task','cleanup','pending'),
          (gen_random_uuid(),'x','publish_batch','{uid(25)}','rust.publish.cleanup','native','native_pending')""")
    return [dict(task_id=uid(i), status=status, resume_candidate=stage, has_publish_history=history,
                 blockers=blockers) for i, (status, _, _, stage, history, blockers) in enumerate(cases, 1)]


def verify(f, rust, c):
    assert int(f.sql("SHOW server_version_num")) // 10000 == 18
    f.sql(f"CREATE ROLE audit_reader LOGIN PASSWORD '{f.password}'; "
          "GRANT SELECT ON tasks TO audit_reader")
    dsn = f.db.replace("postgresql://postgres:", "postgresql://audit_reader:")
    assert dsn != f.db
    env = dict(f.env, DATABASE_URL=dsn, VIDEOROLL_V2_STORAGE_ROOT=str(f.root),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, TOKIO_WORKER_THREADS="2")

    def run(binary, args, expected=0, settings=env):
        proc = subprocess.run([binary, "task-ownership-audit", *args], cwd=f.root, env=settings,
                              timeout=60, capture_output=True)
        assert proc.returncode == expected, (binary.name, args, proc.returncode)
        if expected:
            assert not proc.stdout and proc.stderr
            if binary == c:
                assert len(proc.stderr) < 256 and f.password.encode() not in proc.stderr
        else:
            assert not proc.stderr
        return proc.stdout

    def check(args, total, items, next_after=None):
        reference = run(rust, args)
        output = run(c, args)
        assert output == reference, (args, "report bytes differ")
        assert wire(json.loads(output), dict(items=items, next_after=next_after, note=NOTE,
                                             python_owned_total=total)), args

    check([], 0, [])
    f.sql(f"GRANT SELECT ON {','.join(TABLES)} TO audit_reader")
    items = seed(f)
    n = len(items)
    before = snapshot(f)
    check([], n, items)
    check(["--limit", "0"], n, items[:1], uid(1))
    check(["--limit=-9223372036854775808"], n, items[:1], uid(1))
    check(["--limit=+09", "--after", uid(0).upper()], n, items[:9], uid(9))
    check(["--after=" + uid(9).replace("-", ""), "--limit", "9"], n, items[9:])
    check(["--after", "{" + uid(n) + "}"], n, [])
    check(["--after", "urn:uuid:" + uid(n-1)], n, items[-1:])
    for binary in (rust, c):
        assert b"--limit" in run(binary, ["--help"])
        for args in (["--limit", "-1"], ["--limit=9223372036854775808"], ["--limit", " 3"],
                     ["--limit", "1", "--limit=2"], ["--after"], ["--after", "not-a-uuid"],
                     ["--after", uid(1), "--after", uid(1)], ["--apply"], ["--quiesced"]):
            run(binary, args, 2)
    run(c, [], 1, f.env)
    run(c, ["--after", f.password + "-invalid"], 2)
    assert run(c, [], settings=dict(f.env, DATABASE_URL=dsn)) == run(rust, [])
    assert before == snapshot(f)

    f.sql("ALTER TABLE publish_jobs ENABLE ROW LEVEL SECURITY")
    run(c, [], 1)  # hidden publish history cannot imply a safe resume stage
    f.sql("ALTER TABLE publish_jobs DISABLE ROW LEVEL SECURITY")

    # With defaults read-write/read committed, rows are visible only in the required transaction.
    f.sql("""CREATE SCHEMA audit_guard;
        CREATE VIEW audit_guard.tasks AS SELECT * FROM public.tasks
          WHERE current_setting('transaction_read_only')='on'
            AND current_setting('transaction_isolation')='repeatable read';
        GRANT USAGE ON SCHEMA audit_guard TO audit_reader;
        GRANT SELECT ON audit_guard.tasks TO audit_reader;
        ALTER ROLE audit_reader SET search_path = audit_guard,public""")
    check([], n, items)
    f.sql("ALTER ROLE audit_reader SET default_transaction_read_only = on; "
          "REVOKE SELECT ON outbox_events FROM audit_reader")
    for binary in (rust, c):
        run(binary, [], 1)
    f.sql("GRANT SELECT ON outbox_events TO audit_reader")

    # Lock a blocker table after the page/count queries can succeed. No partial JSON on timeout.
    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-Atq",
                                   "-v", "ON_ERROR_STOP=1"), env=f.env, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as holder:
        try:
            holder.stdin.write("BEGIN; LOCK outbox_events IN ACCESS EXCLUSIVE MODE; SELECT 'locked';\n")
            holder.stdin.flush()
            assert select.select([holder.stdout], [], [], 5)[0] and holder.stdout.readline().strip() == "locked"
            start = time.monotonic()
            run(c, [], 1)
            assert 0.75 < time.monotonic() - start < 5
        finally:
            holder.stdin.close()
            holder.wait(timeout=5)
    assert before == snapshot(f)

    f.sql("""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        SELECT ('bee00000-0000-0000-0000-'||lpad(i::text,12,'0'))::uuid,'url','unknown','failed','python'
        FROM generate_series(1,1001) i""")
    before = snapshot(f)
    items.extend(dict(task_id=f"bee00000-0000-0000-0000-{i:012d}", status="failed", blockers=[],
                      resume_candidate=None, has_publish_history=False) for i in range(1, 1002))
    check([], len(items), items[:100], items[99]["task_id"])
    check(["--limit=9223372036854775807"], len(items), items[:1000], items[999]["task_id"])
    check(["--after", items[999]["task_id"]], len(items), items[1000:])
    assert before == snapshot(f)
    print("PASS PG18 task-ownership-audit: byte-identical Rust/C JSON; 10 blockers, stages,",
          "pagination, argument errors, lock timeout, SELECT-only role, read-only repeatable read, unchanged rows")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--rust", required=True, type=Path)
    parser.add_argument("--parent-netns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("assertions required")
    env = {"PATH": PATH, "LC_ALL": "C"}
    c, rust = args.c.resolve(strict=True), args.rust.resolve(strict=True)
    if not args.parent_netns:
        os.execvpe("unshare", ["unshare", "-mn", "--", sys.executable, "-B", __file__,
                              "--c", str(c), "--rust", str(rust),
                              "--parent-netns", os.readlink("/proc/self/ns/net")], env)
    namespace_check(env, args.parent_netns)
    with tempfile.TemporaryDirectory(prefix="vr-ownership-") as tmp:
        env.update(HOME=tmp, TMPDIR=tmp)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f, rust, c)
        finally:
            f.close()


if __name__ == "__main__":
    main()
