"""Exercise the C task-asset playout route against the disposable test DB/API."""

import hashlib
import json
import os
import subprocess
import urllib.error
import urllib.request
import uuid
from pathlib import Path


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
storage_root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
playout_root = Path(os.environ["VIDEOROLL_V2_PLAYOUT_ROOT"])
storage_root.mkdir(parents=True, exist_ok=True)
playout_root.mkdir(parents=True, exist_ok=True)


def sql(statement):
    return subprocess.check_output(
        [
            "docker",
            "exec",
            "videoroll-worker-test",
            "psql",
            "-U",
            "postgres",
            "-Atq",
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            statement,
        ],
        text=True,
    ).strip()


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def call(path, expected=200):
    request = urllib.request.Request(
        "http://127.0.0.1:18080" + path,
        headers={
            "Authorization": "Bearer " + token,
            "x-videoroll-v2-internal-token": token,
            "Content-Type": "application/json",
        },
        method="POST",
    )
    try:
        response = urllib.request.urlopen(request, timeout=10)
    except urllib.error.HTTPError as error:
        response = error
    body = json.load(response)
    assert response.status == expected, (path, response.status, body)
    return body


task_id, wrong_task_id = str(uuid.uuid4()), str(uuid.uuid4())
asset_ids = [str(uuid.uuid4()) for _ in range(4)]
storage_keys = [f"playout-test/{uuid.uuid4()}.mp4" for _ in asset_ids]
historical_link_id = str(uuid.uuid4())
historical_relative = f"VideoRoll/legacy-{uuid.uuid4()}.mp4"
fixtures = [
    b"first final video fixture\x00\x01",
    b"second final video fixture\x02\x03",
    b"wrong kind fixture",
    b"python playout history fixture\x04\x05",
]
for key, body in zip(storage_keys, fixtures):
    path = storage_root / key
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(body)

setting_key = f"task.title.{task_id}"
title = f" 同一 标题 {task_id[:8]} "
setting_json = json.dumps({"translated_title": title}, ensure_ascii=False)
sql(
    f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{task_id}','local','own','rendered','rust');
        insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{wrong_task_id}','local','own','rendered','rust');
        insert into app_settings(key,value_json,version)
        values('{setting_key}',{literal(setting_json)}::jsonb,1);
        insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values
        ('{asset_ids[0]}','{task_id}','video_final','{storage_keys[0]}',
            '{hashlib.sha256(fixtures[0]).hexdigest()}',{len(fixtures[0])}),
        ('{asset_ids[1]}','{task_id}','video_final','{storage_keys[1]}',
            '{hashlib.sha256(fixtures[1]).hexdigest()}',{len(fixtures[1])}),
        ('{asset_ids[2]}','{task_id}','video_raw','{storage_keys[2]}',
            '{hashlib.sha256(fixtures[2]).hexdigest()}',{len(fixtures[2])}),
        ('{asset_ids[3]}','{task_id}','video_final','{storage_keys[3]}',
            '{hashlib.sha256(fixtures[3]).hexdigest()}',{len(fixtures[3])});
        insert into playout_asset_links(
            id,task_id,asset_id,source_asset_id,ffplayout_channel_id,
            relative_media_path,playout_path,source_checksum,runtime_engine,status,transfer_mode)
        values('{historical_link_id}','{task_id}','{asset_ids[3]}','{asset_ids[3]}',1,
            '{historical_relative}','{playout_root / historical_relative}',
            '{hashlib.sha256(fixtures[3]).hexdigest()}','python','ready','copy');"""
)

links = []
destinations = []
try:
    first = call(f"/api/v1/tasks/{task_id}/assets/{asset_ids[0]}/playout")
    expected_keys = {
        "id",
        "task_id",
        "asset_id",
        "status",
        "ffplayout_channel_id",
        "playout_path",
        "relative_media_path",
        "transfer_mode",
        "source_checksum",
        "created_at",
        "updated_at",
    }
    assert set(first) == expected_keys, first
    assert first["task_id"] == task_id and first["asset_id"] == asset_ids[0]
    assert first["status"] == "ready" and first["ffplayout_channel_id"] == 1
    assert first["relative_media_path"].startswith("VideoRoll/")
    assert first["playout_path"] == first["relative_media_path"]
    assert first["transfer_mode"] in {"copy", "hardlink"}
    assert first["source_checksum"] == hashlib.sha256(fixtures[0]).hexdigest()
    first_destination = playout_root / first["relative_media_path"]
    assert first_destination.read_bytes() == fixtures[0]
    source_status = (storage_root / storage_keys[0]).stat()
    destination_status = first_destination.stat()
    if first["transfer_mode"] == "hardlink":
        assert (source_status.st_dev, source_status.st_ino) == (
            destination_status.st_dev,
            destination_status.st_ino,
        )
    else:
        assert (source_status.st_dev, source_status.st_ino) != (
            destination_status.st_dev,
            destination_status.st_ino,
        )
    destinations.append(first_destination)
    links.append(first["id"])

    replay = call(f"/api/v1/tasks/{task_id}/assets/{asset_ids[0]}/playout")
    assert replay["id"] == first["id"] and replay["relative_media_path"] == first[
        "relative_media_path"
    ]

    second = call(f"/api/v1/tasks/{task_id}/assets/{asset_ids[1]}/playout")
    assert second["relative_media_path"] != first["relative_media_path"]
    assert second["relative_media_path"].startswith("VideoRoll/同一 标题 ")
    second_destination = playout_root / second["relative_media_path"]
    assert second_destination.read_bytes() == fixtures[1]
    destinations.append(second_destination)
    links.append(second["id"])

    historical = call(f"/api/v1/tasks/{task_id}/assets/{asset_ids[3]}/playout")
    assert historical["id"] == historical_link_id
    assert historical["transfer_mode"] == "copy"
    historical_destination = playout_root / historical_relative
    assert historical_destination.read_bytes() == fixtures[3]
    destinations.append(historical_destination)
    links.append(historical_link_id)

    wrong_owner = call(
        f"/api/v1/tasks/{wrong_task_id}/assets/{asset_ids[0]}/playout", 404
    )
    assert wrong_owner["detail"] == "resource not found: final task video not found"
    wrong_kind = call(f"/api/v1/tasks/{task_id}/assets/{asset_ids[2]}/playout", 404)
    assert wrong_kind["detail"] == "resource not found: final task video not found"
    assert sql(
        f"select count(*) from playout_asset_links where asset_id='{asset_ids[0]}' and ffplayout_channel_id=1"
    ) == "1"
    assert sql(
        f"select count(*) from storage_object_refs where owner_type='playout' and owner_id='{first['id']}' and role='source_video'"
    ) == "1"
    assert sql(
        f"select checksum_sha256||':'||size_bytes::text from storage_objects where storage_key='{storage_keys[0]}'"
    ) == f"{hashlib.sha256(fixtures[0]).hexdigest()}:{len(fixtures[0])}"
    print("task playout PASS")
finally:
    if links:
        link_list = ",".join(f"'{link_id}'" for link_id in links)
        sql(
            f"delete from storage_object_refs where owner_type='playout' and owner_id in ({link_list});"
            f"delete from playout_asset_links where id in ({link_list});"
        )
    sql(
        f"delete from assets where task_id='{task_id}';"
        f"delete from tasks where id in ('{task_id}','{wrong_task_id}');"
        f"delete from app_settings where key='{setting_key}';"
        + " ".join(
            f"delete from storage_objects where storage_key='{key}' and not exists "
            f"(select 1 from storage_object_refs where storage_key='{key}');"
            for key in storage_keys
        )
    )
    for destination in destinations:
        destination.unlink(missing_ok=True)
        try:
            destination.parent.rmdir()
        except OSError:
            pass
    for key in storage_keys:
        (storage_root / key).unlink(missing_ok=True)
        try:
            (storage_root / key).parent.rmdir()
        except OSError:
            pass
