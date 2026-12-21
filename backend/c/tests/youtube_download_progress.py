"""YouTube download progress compatibility checks for disposable PostgreSQL."""

import json
import os
from pathlib import Path
import subprocess
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import uuid


root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query], text=True
    ).strip()


def task(*, owner="python"):
    task_id = str(uuid.uuid4())
    sql(f"""insert into tasks(id,source_type,source_url,source_license,status,runtime_owner)
      values('{task_id}','youtube','https://youtu.be/abcdefghijk','own','downloaded','{owner}')""")
    return task_id


def call(task_id, *, expected=200):
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task_id}/youtube_download_progress",
        headers={"x-videoroll-v2-internal-token": token},
    )
    try:
        response = urlopen(request, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


idle = task()
assert call(idle) == {
    "task_id": idle, "status": "idle", "active": False, "progress": 0,
    "downloaded_bytes": 0, "total_bytes": None,
    "speed_bytes_per_second": None, "eta_seconds": None,
    "filename": None, "error": None, "updated_at": None,
}

legacy = task()
sql(f"""insert into app_settings(key,value_json) values
  ('youtube.download_progress.{legacy}',
   '{{"status":"downloading","active":true,"progress":47,"downloaded_bytes":470,
     "total_bytes":1000,"speed_bytes_per_second":12.5,"eta_seconds":8,
     "filename":"fixture.mp4","error":null}}'::jsonb);
  insert into operation_inbox(id,operation_key,status,last_error,lease_until)
  values(gen_random_uuid(),'youtube-download:{legacy}','processing','lost owner',now()-interval '1 minute')""")
legacy_progress = call(legacy)
assert legacy_progress["status"] == "queued"
assert legacy_progress["active"] is False
assert legacy_progress["progress"] == 47
assert legacy_progress["downloaded_bytes"] == 470
assert legacy_progress["total_bytes"] == 1000
assert legacy_progress["speed_bytes_per_second"] == 12.5
assert legacy_progress["eta_seconds"] == 8
assert legacy_progress["filename"] == "fixture.mp4"
assert legacy_progress["error"] == "Download owner lost; awaiting lease recovery"
sql(f"update operation_inbox set status='completed' where operation_key='youtube-download:{legacy}'")
completed_legacy = call(legacy)
assert completed_legacy["status"] == "completed"
assert completed_legacy["progress"] == 100
assert completed_legacy["error"] is None

native = task(owner="rust")
flow, job = str(uuid.uuid4()), str(uuid.uuid4())
key = f"v2/raw/{native}/downloaded.mp4"
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage)
  values('{flow}','{native}',1,'running','download');
  insert into operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,
    runtime_engine,status,lease_until)
  values('{job}','{flow}','{native}','download',1,'vr2:{flow}:download:1',
    'rust-v2','running',now()+interval '1 minute');
  insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{native}','video_raw','{key}',456);
  update tasks set download_stage_job_id='{job}',download_stage_bytes=420,
    download_stage_total_bytes=1000,download_stage_speed=15.5,
    download_stage_eta_seconds=9,download_stage_percent=42,
    download_stage_updated_at=now() where id='{native}'""")
native_progress = call(native)
assert native_progress["status"] == "downloading"
assert native_progress["active"] is True
assert native_progress["progress"] == 42
assert native_progress["downloaded_bytes"] == 420
assert native_progress["total_bytes"] == 1000
assert native_progress["speed_bytes_per_second"] == 15.5
assert native_progress["eta_seconds"] == 9
assert native_progress["filename"] is None
sql(f"update tasks set download_stage_percent=99 where id='{native}'")
assert call(native)["status"] == "storing"
sql(f"update tasks set download_stage_percent=95 where id='{native}'")
assert call(native)["status"] == "processing"
sql(f"update operation_inbox set status='succeeded',lease_until=NULL where id='{job}'")
completed_native = call(native)
assert completed_native["status"] == "completed"
assert completed_native["active"] is False
assert completed_native["progress"] == 100
assert completed_native["downloaded_bytes"] == 456
assert completed_native["total_bytes"] == 456
assert completed_native["filename"] == "downloaded.mp4"
assert completed_native["error"] is None

missing_file_size = task(owner="rust")
missing_flow, missing_job = str(uuid.uuid4()), str(uuid.uuid4())
missing_key = f"v2/raw/{missing_file_size}/from-file.mp4"
path = root / missing_key
path.parent.mkdir(parents=True, exist_ok=True)
path.write_bytes(b"file size fallback")
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage)
  values('{missing_flow}','{missing_file_size}',1,'succeeded','download');
  insert into operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,
    runtime_engine,status)
  values('{missing_job}','{missing_flow}','{missing_file_size}','download',1,
    'vr2:{missing_flow}:download:1','rust-v2','succeeded');
  insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{missing_file_size}','video_raw','{missing_key}',NULL)""")
file_size = len(b"file size fallback")
file_progress = call(missing_file_size)
assert file_progress["status"] == "completed"
assert file_progress["downloaded_bytes"] == file_size
assert file_progress["total_bytes"] == file_size
assert file_progress["filename"] == "from-file.mp4"

call(str(uuid.uuid4()), expected=404)
print("youtube download progress PASS", flush=True)
