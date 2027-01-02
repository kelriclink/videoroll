#!/usr/bin/env python3
"""Real local media, private PG18 over a Unix socket, single C consumer only."""
import hashlib
import json
import os
import secrets
import signal
import subprocess
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path
from uuid import uuid4

ROOT = Path(__file__).resolve().parents[3]
BINARY = Path(os.environ["VIDEOROLL_C_TEST_BINARY"]).resolve(strict=True)
ROLE = [str(BINARY), "download-ordinary-local-worker"]
GATE = "VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_WORKER"
NAME = "vr-download-local-" + secrets.token_hex(8)


def run(*args, **kwargs):
    return subprocess.check_output(args, text=True, timeout=40, **kwargs).strip()


def sql(statement):
    return run("docker", "exec", NAME, "psql", "-XAtq", "-U", "postgres",
               "-v", "ON_ERROR_STOP=1", "-c", statement)


def wait(check, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(.05)
    raise AssertionError("fixture condition not reached")


@contextmanager
def database(root):
    sock = root / "pg"
    sock.mkdir()
    container = run("docker", "run", "-d", "--pull=never", "--network=none", "--name", NAME,
                    "-v", f"{sock}:/var/run/postgresql", "-e", "POSTGRES_PASSWORD=" + secrets.token_hex(20),
                    "pgvector/pgvector:pg18")
    try:
        wait(lambda: subprocess.run(["docker", "exec", NAME, "pg_isready", "-h", "127.0.0.1",
                                     "-U", "postgres"], capture_output=True).returncode == 0, 40)
        assert sql("SHOW server_version_num").startswith("18")
        for file in [ROOT / "backend/c/tests/bootstrap_legacy_for_integration.sql",
                     *sorted((ROOT / "migrations/sql").glob("*.sql"))]:
            with file.open("rb") as source:
                result = subprocess.run(["docker", "exec", "-i", NAME, "psql", "-Xq", "-U", "postgres",
                                         "-v", "ON_ERROR_STOP=1"], stdin=source, capture_output=True, timeout=40)
                assert result.returncode == 0, (file.name, result.stderr[-2000:])
        yield f"host={sock} user=postgres dbname=postgres"
    finally:
        run("docker", "rm", "-fv", container)


@contextmanager
def worker(env):
    p = subprocess.Popen(ROLE, env=env)
    try:
        yield p
    finally:
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                raise


def stop_probe(p):
    # Stop only our real FFprobe, never substitute a successful command.
    children = Path(f"/proc/{p.pid}/task/{p.pid}/children")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and p.poll() is None:
        for child in children.read_text().split():
            try:
                fd = os.pidfd_open(int(child))
                try:
                    if (child in children.read_text().split() and
                            Path(f"/proc/{child}/exe").readlink() == Path("/usr/bin/ffprobe")):
                        signal.pidfd_send_signal(fd, signal.SIGSTOP)
                        return Path(f"/proc/{child}")
                finally:
                    os.close(fd)
            except (FileNotFoundError, ProcessLookupError):
                pass
        time.sleep(.001)
    raise AssertionError("no owned FFprobe observed")


def setting(key, value):
    sql(f"INSERT INTO app_settings(key,value_json) VALUES('workflow.{key}','{json.dumps(value)}') "
        "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")


def exercise(root, db):
    run("/usr/bin/ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=160x90:d=1",
        "-threads", "1", "-c:v", "mpeg4", root / "real.mp4")
    data = (root / "real.mp4").read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    store = root / "media"
    store.mkdir()
    env = {"PATH": "/usr/bin:/bin", "HOME": str(root), "DATABASE_URL": db, GATE: "true",
           "VIDEOROLL_V2_STORAGE_ROOT": str(store), "VIDEOROLL_V2_INTERNAL_TOKEN": secrets.token_hex(32),
           "VIDEOROLL_V2_YT_DLP": "/bin/false", "VIDEOROLL_V2_WORKERS": "1"}

    def seed(kind="good", priority=50):
        task, flow, job = (str(uuid4()) for _ in range(3))
        key = f"v2/raw/{task}/native/source.mp4"
        source = "youtube" if kind == "youtube" else "local"
        config = {"manual": {"manual_download_only": True}, "recovery": {"source_recovery": {}}}.get(kind, {})
        op = f"vr2:{flow}:download:3" if kind != "wrong-key" else f"fixture:{job}"
        sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
                VALUES('{task}','{source}','authorized','created','rust',{priority});
            INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration)
                VALUES('{flow}','{task}','running',3,'download','{json.dumps(config)}');
            INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,
                generation,status,max_attempts) VALUES('{job}','{op}','rust-v2','{flow}','{task}','download',3,'pending',5)""")
        if kind != "fresh":
            if kind == "foreign":
                key = f"v2/raw/{uuid4()}/source.mp4"
            path = store / key
            path.parent.mkdir(parents=True)
            if kind != "missing":
                path.write_bytes(data)
            digest = "NULL" if kind == "unproved" else f"'{sha}'"
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
                f"VALUES(gen_random_uuid(),'{task}','video_raw','{key}',{digest},{len(data)})")
        return job

    def state(job):
        return sql(f"SELECT state,attempts FROM vr2_jobs WHERE id='{job}'")

    def success(job):
        assert sql(f"""SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
            JOIN tasks t ON t.id=j.task_id JOIN assets a ON a.task_id=t.id
            JOIN storage_objects o ON o.storage_key=a.storage_key
            JOIN storage_object_refs r ON r.storage_key=a.storage_key AND r.owner_id=w.id
            JOIN vr2_jobs s ON s.workflow_id=w.id AND s.task_id=t.id AND s.stage='subtitle'
            WHERE j.id='{job}' AND j.state='succeeded' AND j.attempts=1 AND j.lease_token IS NULL
            AND j.operation_key='vr2:'||w.id::text||':download:3' AND t.status='downloaded'
            AND j.result=jsonb_build_object('source','existing_asset','storage_key',a.storage_key,
                'sha256','{sha}','size_bytes',{len(data)}) AND a.duration_ms=1000 AND o.state='live'
            AND o.checksum_sha256='{sha}' AND o.size_bytes={len(data)} AND r.role='video_raw'
            AND w.current_stage='subtitle' AND s.operation_key='vr2:'||w.id::text||':subtitle:3'
            AND s.attempts=0 AND s.max_attempts=5 AND s.state='pending' AND s.generation=3
            AND (SELECT count(*) FROM workflow_events WHERE job_id=j.id AND kind='job.claimed')=1
            AND (SELECT count(*) FROM workflow_events WHERE job_id=j.id AND kind='job.succeeded')=1""") == "1", job

    # The one-shot still works; shut it down before the resident starts.
    once = seed()
    assert "settled: yes" in run(BINARY, "download-ordinary-tick", env=env)
    success(once)
    blocked = [seed(kind, 100) for kind in ("youtube", "fresh", "manual", "recovery", "unproved", "wrong-key", "foreign")]
    def registry(job, state="live", digest=sha):
        sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
            SELECT a.storage_key,'{digest}',a.size_bytes,'{state}',now()+interval '1 day'
            FROM assets a JOIN vr2_jobs j ON j.task_id=a.task_id WHERE j.id='{job}'""")

    for status in ("deleting", "deleted", "live"):
        blocked.append(seed(priority=100))
        registry(blocked[-1], status, "f" * 64 if status == "live" else sha)

    for extra in ({GATE: "false"}, {"VIDEOROLL_V2_DUBBING_BACKEND": "index-echo"},
                  {"VIDEOROLL_V2_WORKER_GATEWAY": "disabled"}, {"VIDEOROLL_V2_REMOTE_RENDER": "true"},
                  {"VIDEOROLL_V2_FFPROBE": "/bin/true"}):
        assert subprocess.run(ROLE, env=env | extra, timeout=3, capture_output=True).returncode == 2

    low, high = seed(), seed(priority=90)
    registry(high)
    setting("global_pause", {"paused": True})
    setting("youtube_download_concurrency", {"max_concurrent": 1})
    quota = str(uuid4())
    sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) "
        f"VALUES('{quota}','youtube-download:{quota}','processing',now()+interval '10 minutes')")
    started = time.monotonic()
    with worker(env) as p:
        time.sleep(.7)
        assert state(high) == "pending|0" and p.poll() is None
        setting("global_pause", {"paused": False})
        time.sleep(3)
        assert state(high) == "pending|0" and p.poll() is None
        sql(f"DELETE FROM operation_inbox WHERE id='{quota}'")
        wait(lambda: state(low) == "succeeded|1", 5)
        elapsed = time.monotonic() - started
        assert 5.8 <= elapsed < 8.8, elapsed
        assert sql(f"SELECT a.started_at<b.started_at AND b.started_at-a.started_at<interval '2 seconds' "
                   f"FROM vr2_jobs a,vr2_jobs b WHERE a.id='{high}' AND b.id='{low}'") == "t"
        success(high)
        success(low)
        p.send_signal(signal.SIGINT)
        assert p.wait(timeout=2) == 0
    assert all(state(j) == "pending|0" for j in blocked)
    print(f"PASS dormant gates, one-shot, pause, quota, idle polling and priority drain ({elapsed:.2f}s), exact receipts", flush=True)

    # A trigger swaps the registered ID before claim COMMIT. The file, bytes,
    # key and digest remain valid: reading just the newest row would succeed.
    replaced, corrupt = seed(), seed()
    sql(f"""CREATE FUNCTION fixture_swap() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.job_id='{replaced}' AND NEW.kind='job.claimed' THEN
            UPDATE assets SET id=gen_random_uuid() WHERE task_id=(SELECT task_id FROM vr2_jobs WHERE id='{replaced}');
        END IF; RETURN NEW; END $$;
        CREATE TRIGGER swap_raw AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_swap();
        UPDATE assets SET sha256=repeat('0',64) WHERE task_id=(SELECT task_id FROM vr2_jobs WHERE id='{corrupt}')""")
    with worker(env) as p:
        wait(lambda: sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{replaced}' "
                         "AND kind='job.ordinary_scope_deferred'") == "1")
        wait(lambda: state(corrupt) == "pending|1")
        assert p.poll() is None and state(replaced) == "pending|0"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{corrupt}' AND kind='job.failed_attempt'") == "1"
        assert sql(f"SELECT count(*) FROM vr2_jobs WHERE stage='subtitle' AND workflow_id IN "
                   f"(SELECT workflow_id FROM vr2_jobs WHERE id IN ('{replaced}','{corrupt}'))") == "0"
    sql(f"UPDATE vr2_workflows SET state='failed' WHERE id IN "
        f"(SELECT workflow_id FROM vr2_jobs WHERE id IN ('{replaced}','{corrupt}'))")
    print("PASS claim-time ID swap and checksum rejection without Subtitle admission", flush=True)

    for action in ("shutdown", "proof", "registry", "pause", "stale", "cancel"):
        job = seed()
        with worker(env) as p:
            probe = stop_probe(p)
            assert state(job) == "running|1"
            if action == "shutdown":
                p.terminate()
                assert p.wait(timeout=3) == 0
            elif action == "proof":
                sql(f"UPDATE assets SET sha256=repeat('b',64) WHERE task_id=(SELECT task_id FROM vr2_jobs WHERE id='{job}')")
            elif action == "registry":
                registry(job, "deleted")
            elif action == "pause":
                setting("global_pause", {"paused": True})
            elif action == "cancel":
                sql(f"UPDATE tasks SET status='canceled' WHERE id=(SELECT task_id FROM vr2_jobs WHERE id='{job}')")
                assert p.wait(timeout=4) == 1
                assert state(job) == "running|1"
            else:
                token = str(uuid4())
                sql(f"UPDATE vr2_jobs SET lease_token='{token}' WHERE id='{job}'")
                assert p.wait(timeout=4) == 1
                assert state(job) == "running|1"
                assert sql(f"SELECT lease_token FROM vr2_jobs WHERE id='{job}'") == token
            if action not in ("stale", "cancel"):
                wait(lambda: state(job) == "pending|0", 8)
                if action == "registry":
                    assert sql(f"SELECT o.state FROM storage_objects o JOIN assets a USING(storage_key) "
                               f"JOIN vr2_jobs j ON j.task_id=a.task_id WHERE j.id='{job}'") == "deleted"
                event = "job.global_paused" if action == "pause" else "job.ordinary_scope_deferred"
                assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='{event}'") == "1"
            assert not probe.exists()
            assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind IN "
                       "('job.failed_attempt','job.succeeded')") == "0"
        sql(f"UPDATE vr2_workflows SET state='failed' WHERE id=(SELECT workflow_id FROM vr2_jobs WHERE id='{job}')")
        setting("global_pause", {"paused": False})
    print("PASS real probe interruption, proof drift, global pause, stale token and cancellation", flush=True)

    # Discard one actual PostgreSQL COMMIT response; never synthesize a success.
    lib = root / "lose.so"
    run("cc", "-shared", "-fPIC", "-I" + run("pg_config", "--includedir"), "-x", "c", "-",
        "-o", lib, "-ldl", "-lpq", input=r'''
#include <dlfcn.h>
#include <libpq-fe.h>
#include <stdlib.h>
#include <string.h>
PGresult *PQexec(PGconn *db, const char *q) {
    static unsigned commits;
    PGresult *(*call)(PGconn *, const char *)=dlsym(RTLD_NEXT, "PQexec");
    PGresult *res=call(db,q);
    if (!strcmp(q,"COMMIT") && res && !strcmp(PQcmdStatus(res),"COMMIT") &&
        ++commits == (unsigned)atoi(getenv("LOSE_COMMIT"))) {
        PQclear(res);
        return NULL;
    }
    return res;
}
''')
    for kind, ordinal, expected in [("good", 1, "running|1"), ("good", 2, "succeeded|1"), ("missing", 2, "pending|0")]:
        first, second = seed(kind, 85), seed()
        with worker(env | {"LD_PRELOAD": str(lib), "LOSE_COMMIT": str(ordinal)}) as p:
            assert p.wait(timeout=5) == 1
        assert state(first) == expected and state(second) == "pending|0"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{first}' AND kind='job.claimed'") == "1"
        if expected == "succeeded|1":
            success(first)
        if kind == "missing":
            assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{first}' "
                       "AND kind='job.ordinary_scope_deferred'") == "1"
        sql(f"UPDATE vr2_workflows SET state='failed' WHERE id IN "
            f"(SELECT workflow_id FROM vr2_jobs WHERE id IN ('{first}','{second}'))")
    print("PASS lost claim/success/deferral COMMIT acknowledgments: fail-stop, no next claim", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="vr-local-") as tmp, database(Path(tmp)) as url:
        exercise(Path(tmp), url)
