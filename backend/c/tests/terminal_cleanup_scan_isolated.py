"""Exercise the real C terminal cursor commands against disposable PostgreSQL 18."""
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
import time
from uuid import UUID

ROOT = Path(__file__).resolve().parents[3]
C = Path(os.environ.get("VIDEOROLL_C_TEST_BINARY", ROOT / "backend/c/.deps/cmake-backend/videoroll-c"))
KEY = "orchestrator.storage_resource_cleanup"
STAMP = "2001-01-01T00:00:00.123456Z"


def uid(number):
    return str(UUID(int=number))


def check(db, storage):
    def sql(query):
        return subprocess.check_output([*db, "-Atq", "-c", query], text=True, timeout=15).strip()

    def state():
        return json.loads(sql(f"SELECT value_json FROM app_settings WHERE key='{KEY}'") or "{}")

    def due():
        sql(f"UPDATE app_settings SET value_json=value_json-'rust_scan_next_due_at' WHERE key='{KEY}'")

    port = subprocess.check_output(["docker", "port", db[2], "5432/tcp"], text=True).strip().rsplit(":", 1)[1]
    env = {
        "PATH": os.environ["PATH"], "HOME": str(storage),
        "DATABASE_URL": f"postgresql://postgres:{PASSWORD}@127.0.0.1:{port}/postgres",
        "VIDEOROLL_V2_STORAGE_ROOT": str(storage), "VIDEOROLL_V2_INTERNAL_TOKEN": secrets.token_hex(32),
        "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP": "true", "VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP": "true",
        "STORAGE_CLEANUP_INTERVAL_SECONDS": "60",
    }

    def tick(**overrides):
        return subprocess.check_output([str(C), "terminal-cleanup-tick"], env=dict(env, **overrides), text=True, timeout=30)

    def file(task, leaf, *, prefix="raw", asset=True, old=True):
        key = f"{prefix}/{uid(task)}/{leaf}"
        path = storage / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("fixture")
        if old:
            os.utime(path, (946684800, 946684800))  # 2000 UTC
        if asset:
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{uid(task)}','video_raw','{key}')")
        return key

    assert sql("SELECT current_setting('server_version_num')::int/10000") == "18"
    sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
          SELECT lpad(to_hex(i),32,'0')::uuid,'local','own','failed','rust','{STAMP}'
          FROM generate_series(1,140) i;
          UPDATE tasks SET status='published',updated_at='{STAMP}' WHERE id IN ('{uid(137)}','{uid(139)}');
          UPDATE tasks SET status='canceled',updated_at='{STAMP}' WHERE id='{uid(138)}';
          UPDATE tasks SET status='canceled',stopped_status='rendered',updated_at='{STAMP}' WHERE id='{uid(140)}';
          UPDATE tasks SET updated_at=now() WHERE id='{uid(136)}';
          INSERT INTO publish_batches(id,task_id,state,expected_targets)
          VALUES(gen_random_uuid(),'{uid(137)}','active','[{{"platform":"bilibili","account_id":"fixture"}}]');
          INSERT INTO subtitle_jobs(id,task_id,status) VALUES(gen_random_uuid(),'{uid(130)}','running');
          UPDATE tasks SET updated_at='{STAMP}' WHERE id='{uid(130)}';""")
    first = file(1, "first")
    orphan = file(1, "orphan", asset=False)
    recent = file(1, "replacement", old=False)
    pending = file(1, "pending")
    registered = file(1, "registered")
    native = file(1, "native", prefix="v2/raw")
    shared = file(1, "shared")
    unknown = file(1, "unrecognized", prefix="foreign")
    tail = file(129, "tail")
    busy = file(130, "busy")
    young = file(136, "young")
    blocked_published = file(137, "batch-active")
    canceled = file(138, "canceled")
    published = file(139, "published")
    stopped = file(140, "resumable")
    sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
          VALUES('{registered}','{'a'*64}',7,'live',now()),('{native}','{'a'*64}',7,'live',now());
          INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
          VALUES('{native}','task','{uid(1)}','fixture');
          INSERT INTO app_settings(key,value_json) VALUES('storage.pending_delete.fixture',
              jsonb_build_object('storage_key','{pending}'));
          INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{uid(140)}','video_raw','{shared}');
          UPDATE tasks SET updated_at='{STAMP}' WHERE id<>'{uid(136)}';""")

    assert "disabled" in tick(VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="0")
    assert "disabled" in tick(VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="0")
    assert not state() and (storage / first).exists()
    sql(f"""INSERT INTO app_settings(key,value_json) VALUES('{KEY}',
          jsonb_build_object('lock_owner','manual:test','lock_until',now()+interval '1 hour',
              'manual_progress',jsonb_build_object('phase','fixture')))""")
    before = state()
    assert tick() == "" and state() == before and (storage / first).exists()
    sql(f"UPDATE app_settings SET value_json=value_json-'lock_owner'-'lock_until' WHERE key='{KEY}'")

    with subprocess.Popen([str(C), "terminal-cleanup-worker"], env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as worker:
        checkpointed = False
        try:
            for _ in range(100):
                if state().get("rust_scan_after_id") == uid(128):
                    checkpointed = True
                    break
                if worker.poll() is not None:
                    break
                time.sleep(.1)
        finally:
            worker.terminate()
            out, err = worker.communicate(timeout=10)
        assert checkpointed, (out, err, state())
        assert worker.returncode == 0 and "scanned=128 matched=1 removed=2" in out, (out, err)
    cursor = state()
    assert cursor["rust_scan_after_at"] == STAMP and cursor["rust_scan_after_id"] == uid(128), cursor
    assert "lock_owner" not in cursor and cursor["manual_progress"] == {"phase": "fixture"}
    assert not (storage / first).exists() and not (storage / orphan).exists() and (storage / tail).exists()
    assert sql(f"SELECT count(*) FROM assets WHERE storage_key='{first}'") == "0"
    assert tick() == "" and state() == cursor  # restart before the due time
    due()
    # Discovery still works, but the plan's table fence now fails. Do not
    # swallow this as a candidate skip or checkpoint beyond task 129.
    sql("ALTER TABLE storage_object_refs RENAME TO refs_temporarily_missing")
    failed = subprocess.run([str(C), "terminal-cleanup-tick"], env=env, text=True,
                            capture_output=True, timeout=30)
    assert failed.returncode == 1 and "terminal scan incomplete" in failed.stderr, failed
    saved = state()
    assert saved["rust_scan_after_id"] == uid(128) and saved["rust_scan_after_at"] == STAMP
    assert "rust_scan_next_due_at" not in saved and (storage / tail).exists()
    sql("ALTER TABLE refs_temporarily_missing RENAME TO storage_object_refs")
    print("PASS plan database failure preserves cursor, due time and candidate")
    assert "scanned=7 matched=1 removed=1" in tick()  # 129..135: failed only, still TTL=0
    assert state()["rust_scan_after_id"] is None and state()["rust_scan_after_at"] is None
    assert not (storage / tail).exists()
    protection = (recent, pending, registered, native, shared, unknown, busy, young, blocked_published, canceled, published, stopped)
    assert all((storage / key).exists() for key in protection)
    assert all(sql(f"SELECT EXISTS(SELECT 1 FROM assets WHERE storage_key='{key}')") == "t" for key in protection)

    sql("INSERT INTO app_settings(key,value_json) VALUES('storage.retention','{\"asset_ttl_days\":1}') "
        "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
    due()
    assert "scanned=128" in tick()
    due()
    assert "scanned=10 matched=2 removed=2" in tick()
    assert state()["rust_scan_after_id"] is None
    assert not (storage / canceled).exists() and not (storage / published).exists()
    assert (storage / blocked_published).exists() and (storage / stopped).exists()
    assert sql(f"SELECT count(*) FROM storage_objects WHERE state='live' AND storage_key IN ('{registered}','{native}')") == "2"
    # Hit the 32-modified-task cap before the end of a short page. Resume from
    # the last visited row, not from the end of the fetched page.
    cap = [file(i, "batch", asset=False) for i in range(1, 34)]
    sql(f"""UPDATE tasks SET updated_at=now() WHERE id>'{uid(33)}';
          UPDATE tasks SET updated_at='{STAMP}' WHERE id<='{uid(33)}';""")
    due()
    assert "scanned=32 matched=32 removed=32" in tick()
    assert state()["rust_scan_after_id"] == uid(32) and (storage / cap[-1]).exists()
    due()
    assert "scanned=1 matched=1 removed=1" in tick()
    assert state()["rust_scan_after_id"] is None and not any((storage / key).exists() for key in cap)
    print("PASS PG18 resident tick, 128-row keyset with equal timestamps, restart, due time and wrap-around")
    print("PASS 32-task cap, default-off, shared lease exclusion and cleanup/retention protections")


PASSWORD = secrets.token_hex(16)


def main(test=check):
    name = "vr-terminal-scan-test-" + secrets.token_hex(5)
    subprocess.run(["docker", "run", "-d", "--pull=never", "--name", name, "-p", "127.0.0.1::5432",
                    "-e", f"POSTGRES_PASSWORD={PASSWORD}", "pgvector/pgvector:pg18"], check=True, stdout=subprocess.DEVNULL)
    try:
        for _ in range(120):
            if subprocess.run(["docker", "exec", name, "pg_isready", "-h", "127.0.0.1", "-U", "postgres"],
                              stdout=subprocess.DEVNULL).returncode == 0:
                break
            time.sleep(.25)
        else:
            raise RuntimeError("disposable PostgreSQL 18 did not become ready")
        db = ["docker", "exec", name, "psql", "-U", "postgres", "-v", "ON_ERROR_STOP=1"]
        for path in [ROOT / "backend/c/tests/bootstrap_legacy_for_integration.sql", *sorted((ROOT / "migrations/sql").glob("*.sql"))]:
            with path.open("rb") as source:
                subprocess.run([*db[:2], "-i", *db[2:], "-q"], stdin=source, check=True, capture_output=True, timeout=30)
        with tempfile.TemporaryDirectory(prefix="vr-terminal-scan-") as directory:
            test(db, Path(directory))
    finally:
        subprocess.run(["docker", "rm", "-f", "-v", name], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
