"""Exercise scoped manual download settlement against disposable PostgreSQL."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import uuid


database_url = os.environ.get("VIDEOROLL_TEST_DATABASE_URL", "postgresql://postgres@127.0.0.1:55432/postgres")
binary = os.environ["VIDEOROLL_C_TEST_BINARY"]
container = os.environ.get("VIDEOROLL_TEST_PG_CONTAINER", "videoroll-worker-test")


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", container, "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query],
        text=True,
    ).strip()


with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parents[3]) as storage:
    root = Path(storage)
    task, flow, job, asset = (str(uuid.uuid4()) for _ in range(4))
    key = f"v2/raw/{task}/source.mp4"
    media = root / key
    media.parent.mkdir(parents=True)
    subprocess.run(
        ["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=32x32:d=1",
         "-c:v", "mpeg4", str(media)],
        check=True,
        timeout=20,
    )
    media_hash = hashlib.sha256(media.read_bytes()).hexdigest()
    size = media.stat().st_size
    sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','created','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state,configuration)
        VALUES('{flow}','{task}',1,'download','running','{{"manual_download_only":true}}');
        INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
        VALUES('{job}','{task}','{flow}',1,'download','vr2:{flow}:download:1','pending');
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES('{asset}','{task}','video_raw','{key}',repeat('0',64),{size});
    """)
    env = {
        **os.environ,
        "DATABASE_URL": database_url,
        "VIDEOROLL_V2_STORAGE_ROOT": storage,
        "VIDEOROLL_V2_INTERNAL_TOKEN": "download-reuse-disposable-fixture-only",
    }

    def reuse():
        return subprocess.run(
            [binary, "download-reuse", task, flow],
            env=env, capture_output=True, text=True, timeout=40,
        )

    try:
        bad = reuse()
        assert bad.returncode == 1 and "checksum or size mismatch" in bad.stderr, bad
        assert sql(f"SELECT state||':'||attempts FROM vr2_jobs WHERE id='{job}'") == "pending:0"
        sql(f"UPDATE assets SET sha256='{media_hash}' WHERE id='{asset}'")
        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
            f"VALUES('{key}','{media_hash}',{size},'deleting',now())")
        fenced = reuse()
        assert fenced.returncode == 1, fenced
        assert sql(f"SELECT count(*) FROM assets WHERE id='{asset}' AND duration_ms IS NULL") == "1"
        assert sql(f"SELECT state||':'||attempts FROM vr2_jobs WHERE id='{job}'") == "pending:0"
        sql(f"DELETE FROM storage_objects WHERE storage_key='{key}'")

        success = reuse()
        assert success.returncode == 0 and "settled: yes" in success.stdout, success
        assert sql(f"SELECT status FROM tasks WHERE id='{task}'") == "downloaded"
        assert sql(f"SELECT state FROM vr2_workflows WHERE id='{flow}'") == "succeeded"
        assert sql(f"SELECT state||':'||attempts FROM vr2_jobs WHERE id='{job}'") == "succeeded:1"
        assert sql(f"SELECT duration_ms FROM assets WHERE id='{asset}'") == "1000"
        assert json.loads(sql(f"SELECT result FROM vr2_jobs WHERE id='{job}'")) == {
            "source": "existing_asset", "storage_key": key, "sha256": media_hash,
            "size_bytes": size,
        }
        assert sql(f"SELECT count(*) FROM storage_object_refs WHERE owner_id='{flow}' "
                   f"AND storage_key='{key}' AND role='video_raw'") == "1"
        replay = reuse()
        assert replay.returncode == 0 and "settled: no" in replay.stdout, replay
        assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}'") == "3"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' "
                   f"AND kind IN ('job.claimed','job.succeeded','workflow.succeeded')") == "3"
        assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{flow}'") == "1"
        print("PASS: digest mismatch, deletion fence rollback, audit events, manual settlement and replay")
    finally:
        sql(f"""
            DELETE FROM storage_object_refs WHERE storage_key='{key}';
            DELETE FROM storage_objects WHERE storage_key='{key}';
            DELETE FROM workflow_events WHERE workflow_id='{flow}';
            DELETE FROM operation_inbox WHERE id='{job}';
            DELETE FROM pipeline_runs WHERE id='{flow}';
            DELETE FROM assets WHERE id='{asset}';
            DELETE FROM tasks WHERE id='{task}';
        """)
