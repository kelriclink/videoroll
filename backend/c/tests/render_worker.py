"""Run only against a disposable videoroll-worker-test PostgreSQL container and C API."""

import uuid, hashlib, subprocess, json, urllib.request as u, urllib.error
import os
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor

admin = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
bootstrap = os.environ["ADMIN_BOOTSTRAP_SECRET"]
storage_root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
storage_root.mkdir(parents=True, exist_ok=True)
(storage_root / "test.mp4").write_bytes(b"native-worker-fixture")
(storage_root / "claim-fixture").mkdir(parents=True, exist_ok=True)
input_fixture = bytes(range(256)) * 1024
(storage_root / "claim-fixture" / "input.mp4").write_bytes(input_fixture)
newer_input_fixture = bytes(reversed(range(256))) * 1024
(storage_root / "claim-fixture" / "newer-input.mp4").write_bytes(newer_input_fixture)
(storage_root / "claim-fixture" / "empty.mp4").write_bytes(b"")
linked_fixture = storage_root / "claim-fixture" / "linked.mp4"
if linked_fixture.exists() or linked_fixture.is_symlink():
    linked_fixture.unlink()
linked_fixture.symlink_to("input.mp4")
(storage_root / "claim-fixture" / "subtitles.srt").write_text(
    "1\n00:00:00,000 --> 00:00:01,000\nWorker subtitle\n"
)
uploaded_fixture = storage_root / "worker-upload-fixture.mp4"
subprocess.run(
    [
        "ffmpeg",
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
        "-f",
        "lavfi",
        "-i",
        "testsrc2=size=1280x720:r=30:d=2",
        "-c:v",
        "libx264",
        "-preset",
        "ultrafast",
        "-qp",
        "0",
        "-movflags",
        "+faststart",
        str(uploaded_fixture),
    ],
    check=True,
)
uploaded_bytes = uploaded_fixture.read_bytes()
assert len(uploaded_bytes) > 2 * 1024 * 1024


def sql(q):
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
            q,
        ],
        text=True,
    ).strip()


def call(path, data=None, auth="", expected=200, method=None):
    req = u.Request(
        "http://127.0.0.1:18080" + path,
        None if data is None else json.dumps(data).encode(),
        {
            "Content-Type": "application/json",
            "Authorization": "Bearer " + auth,
            "x-videoroll-v2-internal-token": (
                auth if path.startswith("/api/v1/") else ""
            ),
        },
        method=method,
    )
    try:
        r = u.urlopen(req, timeout=4)
    except urllib.error.HTTPError as e:
        r = e
    b = json.load(r)
    assert r.status == expected, (path, r.status, b.get("detail"))
    return b


def download(path, auth, range_header=None, expected=200):
    headers = {"Authorization": "Bearer " + auth}
    if range_header is not None:
        headers["Range"] = range_header
    req = u.Request("http://127.0.0.1:18080" + path, headers=headers)
    try:
        response = u.urlopen(req, timeout=4)
    except urllib.error.HTTPError as error:
        response = error
    body = response.read()
    assert response.status == expected, (path, response.status, body[:256])
    return response.headers, body


def upload(path, body, auth, boundary, expected=200):
    req = u.Request(
        "http://127.0.0.1:18080" + path,
        body,
        {
            "Authorization": "Bearer " + auth,
            "Content-Type": "multipart/form-data; boundary=" + boundary,
        },
    )
    try:
        response = u.urlopen(req, timeout=20)
    except urllib.error.HTTPError as error:
        response = error
    payload = json.load(response)
    assert response.status == expected, (path, response.status, payload.get("detail"))
    return payload


sql(
    "insert into app_settings(key,value_json,version) "
    "values('workflow.global_pause','{\"paused\":false,\"samples\":[]}'::jsonb,1) "
    "on conflict(key) do update set value_json=excluded.value_json,"
    "version=app_settings.version+1,updated_at=now()"
)

# This integration test is run against a disposable database that may be reused.
# Retire existing fixture executions so the global claim queue cannot hand
# them to a worker created by this invocation.
sql(
    "update vr2_render_executions e set state='canceled',worker_id=null,"
    "lease_until=null,updated_at=now() from vr2_jobs j,vr2_workflows w,tasks t "
    "where e.job_id=j.id and e.workflow_id=w.id and e.task_id=t.id "
    "and j.workflow_id=w.id and j.task_id=t.id and j.operation_key=j.id::text "
    "and w.state='running' and t.runtime_owner='rust' "
    "and t.source_type::text='local' and t.source_license::text='own' "
    "and e.state in ('queued','running','uploading')"
)


def native_failure_case(worker_id, stage="render", attempt=1, mode="burn_in"):
    task_id, flow_id, job_id, execution_id = [str(uuid.uuid4()) for _ in range(4)]
    fence = uuid.uuid4().hex * 2
    sql(
        f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{task_id}','local','own','subtitle_ready','rust');
        insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
        values('{flow_id}','{task_id}',1,'{stage}','running','{{}}');
        insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
        values('{job_id}','{task_id}','{flow_id}',1,'{stage}','{job_id}','awaiting','{execution_id}');
        insert into vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,attempt,
            mode,fence_token,lease_until,render_spec)
        values('{execution_id}','{job_id}','{flow_id}','{task_id}','{worker_id}','running',
            {attempt},'{mode}','{fence}',now()+interval '4 minutes','{{}}')"""
    )
    return task_id, flow_id, job_id, execution_id, fence


def render_tick():
    binary = os.environ.get(
        "VIDEOROLL_C_TEST_BINARY",
        str(Path(__file__).resolve().parents[1] / ".deps/cmake-build/videoroll-c"),
    )
    subprocess.run([binary, "render-tick"], check=True, timeout=15)


def check_render_recovery(worker, credential, file_part, fence_part, boundary, upload_fence):
    def upload_case():
        task, flow, job, execution, fence = native_failure_case(worker, attempt=5)
        endpoint = f"/render-workers/v1/executions/{execution}"
        body = file_part + fence_part.replace(upload_fence.encode(), fence.encode(), 1)
        asset = upload(endpoint + "/output", body, credential, boundary)
        return task, flow, job, execution, fence, asset, endpoint

    task, flow, job, execution, fence, asset, endpoint = upload_case()
    task_asset_path = f"/api/v1/tasks/{task}/assets/{asset['id']}"
    headers, body = download(task_asset_path + "/download", admin, "bytes=0-2", 206)
    assert body == uploaded_bytes[:3]
    assert headers.get_content_type() == "video/mp4"
    assert headers.get("Accept-Ranges") == "bytes"
    assert headers.get("Content-Range") == f"bytes 0-2/{len(uploaded_bytes)}"
    assert headers.get("Content-Length") == "3"
    assert headers.get("Cache-Control") == "private, no-store"
    headers, body = download(task_asset_path + "/stream", admin, "bytes=-4", 206)
    assert body == uploaded_bytes[-4:]
    assert headers.get_content_type() == "video/mp4"
    assert headers.get("Content-Range") == f"bytes {len(uploaded_bytes) - 4}-{len(uploaded_bytes) - 1}/{len(uploaded_bytes)}"
    _, body = download(task_asset_path + "/download", admin, "bytes=1-0", 400)
    assert json.loads(body)["detail"] == "invalid input: invalid or unsupported Range header"
    _, body = download(
        f"/api/v1/tasks/{task}/assets/{uuid.uuid4()}/download", admin, expected=404
    )
    assert json.loads(body)["detail"] == "resource not found: asset not found"
    _, body = download(task_asset_path + "/download", "0" * 64, expected=401)
    assert json.loads(body)["detail"] == "not authorized"
    assert call(f"/api/v1/tasks/{task}/dubbing_jobs", None, admin) == []
    _, _, corrupt_job, corrupt_execution, _, corrupt_asset, _ = upload_case()
    _, _, live_job, live_execution, _, _, _ = upload_case()
    _, orphan_flow, orphan_job, orphan_execution, _, orphan_asset, _ = upload_case()
    _, _, spent_job, spent_execution, _ = native_failure_case(worker, attempt=5)
    _, _, reset_job, reset_execution, _ = native_failure_case(worker, attempt=2)
    _, _, canceled_job, canceled_execution, _ = native_failure_case(worker, attempt=5)
    _, _, foreign_job, foreign_execution, _ = native_failure_case(worker, attempt=5)
    _, _, failed_job, failed_execution, _ = native_failure_case(worker)
    noop_task, noop_flow, noop_job, noop_execution, _ = native_failure_case(worker, mode="noop")
    noop_key = f"claim-fixture/legacy-noop-{noop_task}.mp4"
    (storage_root / noop_key).write_bytes(input_fixture)
    corrupt_path = storage_root / corrupt_asset["storage_key"]
    corrupt = bytearray(corrupt_path.read_bytes())
    corrupt[-1] ^= 1
    corrupt_path.write_bytes(corrupt)
    sql(
        f"""update render_executions set state='paused' where id in ('{execution}','{reset_execution}');
        update render_executions set state='canceled' where id='{canceled_execution}';
        update render_executions set lease_until=now()-interval '1 minute'
        where id in ('{corrupt_execution}','{orphan_execution}','{spent_execution}','{reset_execution}',
                     '{canceled_execution}','{foreign_execution}');
        delete from storage_object_refs where storage_key='{orphan_asset['storage_key']}'
        and owner_type='workflow' and owner_id='{orphan_flow}' and role='video_final';
        update operation_inbox set external_ticket=gen_random_uuid()::text where id='{foreign_job}';
        update render_executions set state='failed',error_message='',lease_until=null where id='{failed_execution}';
        insert into assets(id,task_id,kind,storage_key)
        values(gen_random_uuid(),'{noop_task}','video_final','{noop_key}');
        update render_executions set state='completed',lease_until=null,
        render_spec='{json.dumps({'request': {'input_key': noop_key}})}',output_json='{{}}'
        where id='{noop_execution}'"""
    )
    render_tick()
    assert sql(f"select state from render_executions where id='{execution}'") == "paused"
    assert sql(f"select status from operation_inbox where id='{job}'") == "awaiting"
    assert sql(f"select status from operation_inbox where id='{failed_job}'") == "failed"
    assert sql(f"select status from operation_inbox where id='{spent_job}'") == "failed"
    assert sql(f"select state||':'||attempt from render_executions where id='{spent_execution}'") == "failed:5"
    assert sql(
        f"select count(*) from workflow_events where job_id='{spent_job}' and kind='render.remote_failed'"
    ) == "1"
    assert sql(
        f"select state,attempt,worker_id,lease_until from render_executions where id='{reset_execution}'"
    ) == "queued|2||"
    assert sql(
        f"select state,lease_until from render_executions where id='{canceled_execution}'"
    ) == "canceled|"
    assert sql(f"select status from operation_inbox where id='{noop_job}'") == "succeeded"
    assert sql(f"select current_stage from pipeline_runs where id='{noop_flow}'") == "dubbing"
    assert sql(
        f"select result_json->>'storage_key' from operation_inbox where id='{noop_job}'"
    ) == noop_key

    complete = {"fence_token": fence, "output_asset_id": asset["id"], "output": {}}
    call(endpoint + "/complete", complete, credential, 409)
    call(endpoint + "/fail", {"fence_token": fence, "error": "paused"}, credential)
    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(lambda _: render_tick(), range(3)))
    render_tick()
    assert sql(
        f"select state,attempt,uploaded_asset_id,lease_until from render_executions where id='{execution}'"
    ) == f"completed|5|{asset['id']}|"
    assert sql(
        f"""select j.result_json=e.output_json from operation_inbox j
        join render_executions e on e.job_id=j.id where j.id='{job}' and j.status='succeeded'"""
    ) == "t"
    assert sql(
        f"select count(*) from operation_inbox where workflow_id='{flow}' and stage='dubbing'"
    ) == "1"
    assert sql(
        f"select count(*) from workflow_events where job_id='{job}' and kind='job.succeeded'"
    ) == "1"
    assert call(endpoint + "/complete", complete, credential)["state"] == "completed"
    call(endpoint + "/complete", dict(complete, fence_token="old-fence"), credential, 409)
    for candidate_job, candidate_execution, state in (
        (corrupt_job, corrupt_execution, "uploading"),
        (orphan_job, orphan_execution, "uploading"),
        (live_job, live_execution, "uploading"),
        (foreign_job, foreign_execution, "running"),
        (canceled_job, canceled_execution, "canceled"),
    ):
        assert sql(f"select status from operation_inbox where id='{candidate_job}'") == "awaiting"
        assert sql(f"select state from render_executions where id='{candidate_execution}'") == state
    # Remove the live/queued fixtures from renderer selection for later cases.
    sql(
        f"""update render_executions set state='canceled',lease_until=null
        where id in ('{live_execution}','{reset_execution}');
        update operation_inbox set status='canceled' where id='{reset_job}'"""
    )
    print("render recovery PASS", flush=True)


def check_task_asset_delete():
    task, asset, link, flow = [str(uuid.uuid4()) for _ in range(4)]
    key = f"v2/render/{task}/final-{asset}.mp4"
    asset_file = storage_root / key
    asset_file.parent.mkdir(parents=True, exist_ok=True)
    asset_file.write_bytes(b"keep ffplayout destination")
    sql(
        f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{task}','local','own','rendered','rust');
        insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
        values('{asset}','{task}','video_final','{key}',repeat('a',64),{asset_file.stat().st_size});
        insert into pipeline_runs(id,task_id,engine,workflow_name,state,generation,current_stage)
        values('{flow}','{task}','rust-v2','asset-delete-fixture','succeeded',1,'render');
        insert into storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
        values('{key}',repeat('a',64),{asset_file.stat().st_size},'live',now()+interval '2 days');
        insert into storage_object_refs(storage_key,owner_type,owner_id,role) values
            ('{key}','task','{task}','video_final'),
            ('{key}','workflow','{flow}','video_final');
        insert into playout_asset_links(id,task_id,asset_id,runtime_engine,status)
        values('{link}','{task}','{asset}','rust-v2','ready');
        insert into storage_object_refs(storage_key,owner_type,owner_id,role)
        values('{key}','playout','{link}','video_final');
        insert into subtitles(id,task_id,format,storage_key)
        values(gen_random_uuid(),'{task}','srt','{key}')"""
    )
    path = f"/api/v1/tasks/{task}/assets/{asset}"
    assert call(path, None, admin, method="DELETE") == {"deleted": True}
    assert sql(f"select count(*) from assets where id='{asset}'") == "0"
    assert sql(f"select count(*) from playout_asset_links where id='{link}'") == "0"
    assert sql(f"select count(*) from subtitles where task_id='{task}' and storage_key='{key}'") == "0"
    assert sql(f"select count(*) from storage_object_refs where storage_key='{key}'") == "0"
    assert sql(
        f"select state||':'||(retain_until<=now())::text from storage_objects where storage_key='{key}'"
    ) == "live:true"
    assert asset_file.read_bytes() == b"keep ffplayout destination"

    wrong_kind_task, wrong_kind_asset = [str(uuid.uuid4()) for _ in range(2)]
    wrong_kind_key = f"v2/raw/{wrong_kind_task}/source.mp4"
    sql(
        f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{wrong_kind_task}','local','own','downloaded','rust');
        insert into assets(id,task_id,kind,storage_key)
        values('{wrong_kind_asset}','{wrong_kind_task}','video_raw','{wrong_kind_key}')"""
    )
    error = call(
        f"/api/v1/tasks/{wrong_kind_task}/assets/{wrong_kind_asset}",
        None,
        admin,
        400,
        method="DELETE",
    )
    assert error["detail"] == "invalid input: only video_final assets can be deleted"
    assert sql(f"select count(*) from assets where id='{wrong_kind_asset}'") == "1"

    protected_task, protected_asset, protected_flow, protected_job = [
        str(uuid.uuid4()) for _ in range(4)
    ]
    protected_key = f"v2/render/{protected_task}/protected.mp4"
    sql(
        f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
        values('{protected_task}','local','own','rendered','rust');
        insert into assets(id,task_id,kind,storage_key)
        values('{protected_asset}','{protected_task}','video_final','{protected_key}');
        insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
        values('{protected_flow}','{protected_task}',1,'render','running','{{}}');
        insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
        values('{protected_job}','{protected_task}','{protected_flow}',1,'render','{protected_job}','pending')"""
    )
    error = call(
        f"/api/v1/tasks/{protected_task}/assets/{protected_asset}",
        None,
        admin,
        409,
        method="DELETE",
    )
    assert error["detail"] == (
        "conflict: unfinished workflow or uncertain platform operation still needs this asset"
    )
    assert sql(f"select count(*) from assets where id='{protected_asset}'") == "1"
    print("task asset deletion PASS", flush=True)


for engine, prefix in [("rust-v2", ""), ("python", "vre_")]:
    token = prefix + uuid.uuid4().hex * 2
    sql(
        f"insert into render_worker_enrollments(id,token_hash,runtime_engine,expires_at) values(gen_random_uuid(),'{hashlib.sha256(token.encode()).hexdigest()}','{engine}',now()+interval '1 hour')"
    )
    base = "/render-workers/v1/"
    data = dict(
        name="node",
        worker_key=str(uuid.uuid4()),
        platform="linux",
        enrollment_token=token,
    )
    b = call(base + "enroll", data)
    w = b["worker"]["id"]
    k = b["credential"]
    call(base + "enroll", data, expected=401)
    h = base + w + "/heartbeat"
    d = dict(status="busy", resources={"a": 1})
    call(h, d, "0" * 64, 401)
    assert call(h, d, k)["resources"] == {"a": 1}
    t, f, j, e = [str(uuid.uuid4()) for _ in range(4)]
    sql(
        f"insert into tasks(id,source_type,source_license,status,runtime_owner) values('{t}','local','own','subtitle_ready','{ 'rust' if not prefix else 'python'}')"
    )
    if prefix:
        sql(
            f"insert into render_jobs(id,task_id,status,lease_owner) values('{j}','{t}','running','render-worker:{e}');insert into render_executions(id,render_job_id,worker_id) values('{e}','{j}','{w}')"
        )
    else:
        sql(
            f"insert into vr2_workflows(id,task_id,generation,current_stage,state) values('{f}','{t}',1,'render','running');insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket) values('{j}','{t}','{f}',1,'render','{j}','awaiting','{e}');insert into vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,lease_until,fence_token) values('{e}','{j}','{f}','{t}','{w}','running',now()+interval '1 minute','isolated-fence-1234')"
        )
        claim = base + w + "/claim"
        req = dict(
            available_slots=1, accepted_transfer_modes=["http"], available_encoders=[]
        )
        call(claim, req, "0" * 64, 401)
        call(claim, dict(req, available_slots="1"), "0" * 64, 422)
        call(claim, dict(req, accepted_transfer_modes=[1]), "0" * 64, 422)
        call(claim, dict(req, available_encoders=["a" * 81]), k, 422)
        call(claim, dict(req, available_slots=0), "0" * 64, 401)
        spec = dict(
            schema_version=1,
            render_job_id=j,
            task_id=t,
            mode="dub_burn_in",
            request={},
            artifacts=[
                dict(
                    role="video",
                    storage_key="test.mp4",
                    size_bytes=16,
                    sha256=None,
                    download_url="/test.mp4",
                )
            ],
        )
        sql(
            f"""update vr2_workflows set current_stage='dubbing' where id='{f}';
        update vr2_jobs set stage='dubbing' where id='{j}';
        update vr2_render_executions set state='queued',worker_id=null,lease_until=null,attempt=0,mode='dub_burn_in' where id='{e}'"""
        )
        assert call(claim, req, k)["execution"] is None
        sql(
            f"""update vr2_render_workers set capabilities='{{"dub_burn_in":true}}' where id='{w}'"""
        )
        assert call(claim, dict(req, available_slots=0), k)["execution"] is None
        call(claim, req, k, 409)
        assert sql(f"select attempt from vr2_render_executions where id='{e}'") == "0"
        sql(
            f"""update vr2_render_executions set render_spec='{json.dumps(spec)}' where id='{e}'"""
        )
        sql(f"update vr2_render_workers set draining=true where id='{w}'")
        assert call(claim, req, k)["execution"] is None
        sql(f"update vr2_render_workers set draining=false where id='{w}'")
        with ThreadPoolExecutor(2) as pool:
            replies = list(pool.map(lambda _: call(claim, req, k), range(2)))
        [result] = [r for r in replies if r["execution"]]
        first = result["execution"]
        assert (
            first["id"] == e
            and first["attempt"] == 1
            and result["render_spec"] == first["render_spec"] == spec
        )
        sql(
            f"update vr2_render_executions set lease_until=now()-interval '1 minute' where id='{e}'"
        )
        second = call(claim, req, k)["execution"]
        assert second["attempt"] == 2 and first["fence_token"] != second["fence_token"]
        call(
            base + "executions/" + e + "/progress",
            dict(fence_token=first["fence_token"], progress=15),
            k,
            409,
        )
    if prefix:
        sql(
            f"update render_executions set fence_token='isolated-fence-1234' where id='{e}'"
        )
    a = base + "executions/" + e + "/"
    d1 = dict(
        fence_token="isolated-fence-1234" if prefix else second["fence_token"],
        metrics={},
        progress=33,
    )
    call(a + "progress", dict(d1, fence_token="wrong-fence-123456"), k, 409)
    sql(
        f"update render_executions set lease_until=now()-interval '1 minute' where id='{e}'"
    )
    call(a + "heartbeat", d1, k, 409)
    assert sql(f"select progress from render_executions where id='{e}'") == "0"
    sql(
        f"update render_executions set lease_until=now()+interval '1 minute' where id='{e}'"
    )
    for x in ["heartbeat", "progress", "logs"]:
        assert call(a + x, dict(d1, text="你好"), k)["progress"] == 33
    assert not call(a + "cancel", None, k)["cancel_requested"]
    assert sql(f"select log_tail from render_executions where id='{e}'") == "你好"
    if prefix:
        call(
            a + "fail",
            {"fence_token": "isolated-fence-1234", "error": "legacy failure"},
            k,
            401,
        )
        call(a + "output?fence_token=wrong-fence-1234", None, k, 409)
        call(a + "output?fence_token=isolated-fence-1234", None, k, 404)
        legacy_asset_id = str(uuid.uuid4())
        fixture_sha = hashlib.sha256((storage_root / "test.mp4").read_bytes()).hexdigest()
        sql(
            f"""insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
            values('{legacy_asset_id}','{t}','video_final','test.mp4','{fixture_sha}',21);
            update render_executions set output_json=jsonb_build_object('uploaded_output_asset_id','{legacy_asset_id}') where id='{e}'"""
        )
        legacy_output = call(a + "output?fence_token=isolated-fence-1234", None, k)
        assert legacy_output["id"] == legacy_asset_id
        assert legacy_output["kind"] == "video_final"
        assert legacy_output["storage_key"] == "test.mp4"
        assert "task_id" not in legacy_output
        call(h, d, k)
        call("/api/v1/render-management/executions/" + e + "/requeue", {}, admin)
        assert sql(f"select active_jobs from render_workers where id='{w}'") == "0"
    else:
        sql(
            f"update render_executions set state='canceled',lease_until=now()-interval '1 minute' where id='{e}'"
        )
        stopped = call(
            a + "fail",
            {"fence_token": d1["fence_token"], "error": "worker stopped"},
            k,
        )
        assert stopped["state"] == "canceled" and stopped["lease_until"] is None
        t2, f2, j2, e2 = [str(uuid.uuid4()) for _ in range(4)]
        key = "claim-fixture/input.mp4"
        digest = hashlib.sha256((storage_root / key).read_bytes()).hexdigest()
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner) values('{t2}','local','own','subtitle_ready','rust');
        insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values(gen_random_uuid(),'{t2}','video_raw','{key}','{digest}',{len(input_fixture)});
        insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration) values('{f2}','{t2}',1,'render','running','{{}}');
        insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket) values('{j2}','{t2}','{f2}',1,'render','{j2}','awaiting','{e2}');
        insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,render_spec) values('{e2}','{j2}','{f2}','{t2}','queued',0,'{{}}')"""
        )
        normal = call(claim, req, k)
        assert normal["execution"]["id"] == e2
        assert normal["render_spec"]["mode"] == "noop"
        assert sql(f"select mode from render_executions where id='{e2}'") == "noop"
        assert normal["render_spec"]["request"]["native_profile_frozen"] is False
        assert normal["render_spec"]["request"]["input_key"] == key
        assert normal["render_spec"]["artifacts"][0]["size_bytes"] == len(
            (storage_root / key).read_bytes()
        )
        assert normal["render_spec"]["artifacts"][0]["sha256"] == digest
        output_path = base + "executions/" + e2 + "/output"
        output_fence = normal["execution"]["fence_token"]
        error_headers, error_body = download(output_path, k, expected=400)
        assert error_headers["Content-Type"] == "text/plain; charset=utf-8"
        assert error_body == b"Failed to deserialize query string: missing field `fence_token`"
        error_headers, error_body = download(
            output_path + "?fence_token=" + output_fence + "&fence_token=wrong-fence-1234",
            k, expected=400,
        )
        assert error_headers["Content-Type"] == "text/plain; charset=utf-8"
        assert error_body == b"Failed to deserialize query string: duplicate field `fence_token`"
        call(output_path + "?fence_token=wrong-fence-1234", None, k, 409)
        call(output_path + "?fence_token=" + output_fence, None, k, 404)
        output_asset_id = sql(
            f"select id::text from assets where task_id='{t2}' and storage_key='{key}' order by created_at desc limit 1"
        )
        sql(
            f"update vr2_render_executions set uploaded_asset_id='{output_asset_id}' where id='{e2}'"
        )
        output_asset = call(output_path + "?fence_token=" + output_fence, None, k)
        assert output_asset["id"] == output_asset_id
        assert output_asset["task_id"] == t2
        assert output_asset["storage_key"] == key
        assert output_asset["kind"] == "video_raw"
        assert output_asset["size_bytes"] == len(input_fixture)
        api_output = call("/api" + output_path + "?fence_token=" + output_fence, None, k)
        assert api_output == output_asset

        upload_task, upload_flow, upload_job, upload_execution = [
            str(uuid.uuid4()) for _ in range(4)
        ]
        upload_fence = uuid.uuid4().hex * 2
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{upload_task}','local','own','subtitle_ready','rust');
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{upload_flow}','{upload_task}',1,'render','running','{{}}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{upload_job}','{upload_task}','{upload_flow}',1,'render','{upload_job}','awaiting','{upload_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,attempt,mode,fence_token,lease_until,render_spec)
            values('{upload_execution}','{upload_job}','{upload_flow}','{upload_task}','{w}','running',1,'burn_in','{upload_fence}',now()+interval '4 minutes','{{}}')"""
        )
        boundary = "worker-output-" + uuid.uuid4().hex
        file_part = (
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"render.mp4\"\r\n"
            "Content-Type: video/mp4\r\n\r\n"
        ).encode() + uploaded_bytes + b"\r\n"
        fence_part = (
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"fence_token\"\r\n\r\n"
            f"{upload_fence}\r\n--{boundary}--\r\n"
        ).encode()
        bad_boundary = "worker-output-bad-" + uuid.uuid4().hex
        bad_upload = (
            f"--{bad_boundary}\r\nContent-Disposition: form-data; name=\"fence_token\"\r\n\r\n"
            f"{'0' * 64}\r\n--{bad_boundary}\r\n"
            "Content-Disposition: form-data; name=\"file\"; filename=\"render.mp4\"\r\n"
            "Content-Type: video/mp4\r\n\r\n"
        ).encode() + uploaded_bytes + f"\r\n--{bad_boundary}--\r\n".encode()
        upload_path = f"/api/render-workers/v1/executions/{upload_execution}/output"
        destination = (
            storage_root
            / "v2"
            / "render"
            / upload_task
            / f"remote-{upload_execution}.mp4"
        )
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.symlink_to(uploaded_fixture)
        upload(upload_path, bad_upload, k, bad_boundary, 400)
        assert destination.is_symlink()
        destination.unlink()
        upload(upload_path, bad_upload, k, bad_boundary, 409)
        uploaded = upload(upload_path, file_part + fence_part, k, boundary)
        assert uploaded["task_id"] == upload_task
        assert uploaded["kind"] == "video_final"
        assert uploaded["sha256"] == hashlib.sha256(uploaded_bytes).hexdigest()
        assert uploaded["size_bytes"] == len(uploaded_bytes)
        assert (storage_root / uploaded["storage_key"]).read_bytes() == uploaded_bytes
        assert sql(
            f"select state || ':' || uploaded_asset_id::text from vr2_render_executions where id='{upload_execution}'"
        ) == "uploading:" + uploaded["id"]
        assert call(
            f"/render-workers/v1/executions/{upload_execution}/output?fence_token={upload_fence}",
            None,
            k,
        )["id"] == uploaded["id"]
        sql(
            f"update vr2_render_executions set lease_until=now()-interval '1 minute' where id='{upload_execution}'"
        )
        complete_path = f"/render-workers/v1/executions/{upload_execution}/complete"
        completion = {
            "fence_token": upload_fence,
            "output_asset_id": uploaded["id"],
            "output": {},
        }
        call(complete_path, completion, k, 409)
        sql(
            f"update vr2_render_executions set lease_until=now()+interval '4 minutes' where id='{upload_execution}'"
        )
        call(complete_path, dict(completion, fence_token="wrong-completion-fence"), k, 409)
        completed = call(complete_path, completion, k)
        assert completed["id"] == upload_execution
        assert completed["state"] == "completed" and completed["progress"] == 100
        assert sql(
            f"select state||':'||progress from render_executions where id='{upload_execution}'"
        ) == "completed:100"
        assert sql(f"select state from vr2_jobs where id='{upload_job}'") == "succeeded"
        assert sql(f"select current_stage from vr2_workflows where id='{upload_flow}'") == "dubbing"
        assert sql(
            f"select result_json->>'asset_id' from operation_inbox where id='{upload_job}'"
        ) == uploaded["id"]
        assert call(complete_path, completion, k)["state"] == "completed"
        call(complete_path, dict(completion, fence_token="wrong-completion-fence"), k, 409)
        sql(
            f"update render_executions set uploaded_asset_id=null,metrics=COALESCE(metrics,'{{}}'::jsonb)||jsonb_build_object('resource_retired',true) where id='{upload_execution}'"
        )
        assert call(complete_path, completion, k)["state"] == "completed"
        call(complete_path, dict(completion, fence_token="wrong-completion-fence"), k, 409)

        noop_task, noop_flow, noop_job, noop_execution = [
            str(uuid.uuid4()) for _ in range(4)
        ]
        noop_fence = uuid.uuid4().hex * 2
        noop_spec = {"request": {"input_key": key}}
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{noop_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
            values(gen_random_uuid(),'{noop_task}','video_raw','{key}','{digest}',{len(input_fixture)});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{noop_flow}','{noop_task}',1,'render','running','{{}}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{noop_job}','{noop_task}','{noop_flow}',1,'render','{noop_job}','awaiting','{noop_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,
                attempt,mode,fence_token,lease_until,render_spec)
            values('{noop_execution}','{noop_job}','{noop_flow}','{noop_task}','{w}','running',
                1,'noop','{noop_fence}',now()+interval '4 minutes','{json.dumps(noop_spec)}')"""
        )
        noop_path = f"/render-workers/v1/executions/{noop_execution}/complete"
        noop_body = {"fence_token": noop_fence, "output": {}}
        noop_completed = call(noop_path, noop_body, k)
        assert noop_completed["state"] == "completed" and noop_completed["progress"] == 100
        assert sql(
            f"select count(*) from assets where task_id='{noop_task}' and kind::text='video_final' and storage_key='{key}'"
        ) == "1"
        assert sql(f"select status::text from tasks where id='{noop_task}'") == "rendered"
        assert sql(
            f"select result_json->>'asset_id' from operation_inbox where id='{noop_job}'"
        ) == ""
        assert call(noop_path, noop_body, k)["state"] == "completed"

        p2_task, p2_flow, p2_job, p2_execution = [str(uuid.uuid4()) for _ in range(4)]
        p2_fence = uuid.uuid4().hex * 2
        p2_model_job = str(uuid.uuid4())
        p2_key = f"v2/render/{p2_task}/remote-{p2_execution}.mp4"
        p2_file = storage_root / p2_key
        p2_file.parent.mkdir(parents=True, exist_ok=True)
        p2_file.write_bytes(uploaded_bytes)
        p2_digest = hashlib.sha256(uploaded_bytes).hexdigest()
        p2_srt_key = "claim-fixture/subtitles.srt"
        p2_srt_digest = hashlib.sha256((storage_root / p2_srt_key).read_bytes()).hexdigest()
        p2_spec = {
            "request": {
                "input_key": key,
                "dubbing_source_srt_key": p2_srt_key,
                "dubbing_model_job_id": p2_model_job,
            }
        }
        p2_asset = str(uuid.uuid4())
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{p2_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values
            (gen_random_uuid(),'{p2_task}','video_raw','{key}','{digest}',{len(input_fixture)}),
            (gen_random_uuid(),'{p2_task}','subtitle_srt','{p2_srt_key}','{p2_srt_digest}',{(storage_root / p2_srt_key).stat().st_size}),
            ('{p2_asset}','{p2_task}','video_dubbed','{p2_key}','{p2_digest}',{len(uploaded_bytes)});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{p2_flow}','{p2_task}',1,'dubbing','running','{{}}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{p2_job}','{p2_task}','{p2_flow}',1,'dubbing','{p2_job}','awaiting','{p2_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,
                attempt,mode,fence_token,lease_until,render_spec,uploaded_asset_id)
            values('{p2_execution}','{p2_job}','{p2_flow}','{p2_task}','{w}','uploading',
                1,'dub_burn_in','{p2_fence}',now()+interval '4 minutes','{json.dumps(p2_spec)}','{p2_asset}')"""
        )
        p2_path = f"/render-workers/v1/executions/{p2_execution}/complete"
        p2_body = {"fence_token": p2_fence, "output": {}}
        p2_completed = call(p2_path, p2_body, k)
        assert p2_completed["state"] == "completed"
        assert sql(f"select dubbing_model_status from operation_inbox where id='{p2_job}'") == "succeeded"
        assert sql(f"select dubbing_model_job_id::text from operation_inbox where id='{p2_job}'") == p2_model_job
        assert sql(f"select current_stage from vr2_workflows where id='{p2_flow}'") == "publish"
        assert call(p2_path, p2_body, k)["state"] == "completed"

        check_render_recovery(w, k, file_part, fence_part, boundary, upload_fence)
        check_task_asset_delete()

        artifact_path = base + "executions/" + e2 + "/artifacts/input"
        headers, body = download(artifact_path, k)
        assert body == (storage_root / key).read_bytes()
        assert headers.get_content_type() == "application/octet-stream"
        assert headers.get("Accept-Ranges") == "bytes"
        assert headers.get("X-Content-Type-Options") == "nosniff", dict(headers.items())
        assert headers.get("Content-Length") == str(len(body))
        headers, body = download(artifact_path, k, "bytes=2-8", 206)
        assert body == (storage_root / key).read_bytes()[2:9]
        assert headers.get("Content-Range") == f"bytes 2-8/{len((storage_root / key).read_bytes())}"
        headers, body = download(artifact_path, k, "bytes=20-", 206)
        assert body == input_fixture[20:]
        headers, body = download(artifact_path, k, "bytes=0-999999", 206)
        assert body == input_fixture
        assert headers.get("Content-Range") == f"bytes 0-{len(input_fixture) - 1}/{len(input_fixture)}"
        headers, body = download(artifact_path, k, "bytes=-5", 206)
        assert body == input_fixture[-5:]
        _, body = download(artifact_path, k, "bytes=999999-", 400)
        assert json.loads(body)["detail"] == "invalid input: invalid Range header"
        _, body = download(artifact_path, k, "bytes=0-1,4-5", 400)
        assert json.loads(body)["detail"] == "invalid input: invalid Range header"
        _, body = download(artifact_path, "0" * 64, "bytes=999999-", 401)
        assert json.loads(body)["detail"] == "not authorized"
        _, body = download(base + "executions/" + e2 + "/artifacts/missing", k, expected=404)
        assert json.loads(body)["detail"] == "resource not found: render artifact role missing"
        api_artifact_path = "/api" + artifact_path
        headers, body = download(api_artifact_path, k, "bytes=0-2", 206)
        assert body == input_fixture[:3]
        empty_spec = normal["render_spec"]
        empty_spec["artifacts"][0]["storage_key"] = "claim-fixture/empty.mp4"
        sql(
            f"update vr2_render_executions set render_spec='{json.dumps(empty_spec)}' where id='{e2}'"
        )
        _, body = download(artifact_path, k, expected=404)
        assert json.loads(body)["detail"] == "resource not found: render input file is empty"
        empty_spec["artifacts"][0]["storage_key"] = "claim-fixture/linked.mp4"
        sql(
            f"update vr2_render_executions set render_spec='{json.dumps(empty_spec)}' where id='{e2}'"
        )
        _, body = download(artifact_path, k, expected=400)
        assert json.loads(body)["detail"] == "invalid input: symbolic link in storage path"
        empty_spec["artifacts"][0]["storage_key"] = "claim-fixture/missing.mp4"
        sql(
            f"update vr2_render_executions set render_spec='{json.dumps(empty_spec)}' where id='{e2}'"
        )
        _, body = download(artifact_path, k, expected=500)
        assert json.loads(body)["detail"] == "internal server error"
        sql(
            f"update vr2_render_executions set lease_until=now()-interval '1 minute' where id='{e2}'"
        )
        _, body = download(artifact_path, k, expected=409)
        assert json.loads(body)["detail"] == "conflict: render lease expired"
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{e2}'"
        )
        runtime_task, runtime_flow, runtime_job, runtime_execution = [
            str(uuid.uuid4()) for _ in range(4)
        ]
        runtime_settings = {
            "burn_in": False,
            "soft_sub": False,
            "video_codec": "h264",
            "video_crf": 58,
            "video_preset": "FAST",
            "use_intel_gpu": True,
            "ass_style": "legacy profile value is ignored",
            "rate_control": "cbr",
            "bitrate_kbps": 8000,
        }
        sql(
            f"""insert into app_settings(key,value_json,version)
            values('subtitle.auto_profile','{json.dumps(runtime_settings)}',1)
            on conflict(key) do update set value_json=excluded.value_json,version=app_settings.version+1,updated_at=now();
            insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{runtime_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
            values(gen_random_uuid(),'{runtime_task}','video_raw','{key}','{digest}',{len(input_fixture)});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{runtime_flow}','{runtime_task}',1,'render','running','{{"legacy_auto_runtime_profile":true}}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{runtime_job}','{runtime_task}','{runtime_flow}',1,'render','{runtime_job}','awaiting','{runtime_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{runtime_execution}','{runtime_job}','{runtime_flow}','{runtime_task}','queued',0,'noop','{{}}')"""
        )
        runtime_claim = call(claim, req, k)["execution"]
        assert runtime_claim["id"] == runtime_execution
        assert runtime_claim["render_spec"]["request"]["native_profile_frozen"] is False
        runtime_render = runtime_claim["render_spec"]["request"]["render"]
        assert runtime_render["burn_in"] is False and runtime_render["soft_sub"] is False
        assert runtime_render["video_codec"] == "h264"
        assert runtime_render["video_crf"] == 58 and runtime_render["video_preset"] == "fast"
        assert runtime_render["use_intel_gpu"] is True
        assert runtime_render["ass_style"] == "clean_white"
        assert runtime_render["rate_control"] is None and runtime_render["bitrate_kbps"] is None
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{runtime_execution}'"
        )
        standalone_task, standalone_flow, standalone_job, standalone_execution = [
            str(uuid.uuid4()) for _ in range(4)
        ]
        invalid_runtime_settings = {
            "burn_in": False,
            "soft_sub": True,
            "video_codec": "h264",
            "video_crf": "not-an-integer",
            "video_preset": "fast",
            "use_intel_gpu": False,
        }
        standalone_config = json.dumps(
            {
                "standalone_subtitle_runtime_profile": True,
                "render": {"video_codec": "av1", "video_crf": 40, "use_intel_gpu": True},
            }
        )
        sql(
            f"""insert into app_settings(key,value_json,version)
            values('subtitle.auto_profile','{json.dumps(invalid_runtime_settings)}',1)
            on conflict(key) do update set value_json=excluded.value_json,version=app_settings.version+1,updated_at=now();
            insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{standalone_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
            values(gen_random_uuid(),'{standalone_task}','video_raw','{key}','{digest}',{len(input_fixture)});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{standalone_flow}','{standalone_task}',1,'render','running','{standalone_config}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{standalone_job}','{standalone_task}','{standalone_flow}',1,'render','{standalone_job}','awaiting','{standalone_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{standalone_execution}','{standalone_job}','{standalone_flow}','{standalone_task}','queued',0,'noop','{{}}')"""
        )
        standalone_claim = call(claim, req, k)
        assert standalone_claim["execution"]["id"] == standalone_execution
        standalone_render = standalone_claim["render_spec"]["request"]["render"]
        assert standalone_render["burn_in"] is True and standalone_render["soft_sub"] is False
        assert standalone_render["video_codec"] == "av1"
        assert standalone_render["video_crf"] == 40 and standalone_render["video_preset"] is None
        assert standalone_render["use_intel_gpu"] is True
        assert standalone_render["ass_style"] == "clean_white"
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{standalone_execution}'"
        )
        sql(
            f"update app_settings set value_json='{json.dumps(runtime_settings)}' where key='subtitle.auto_profile'"
        )
        resume_task, resume_flow, resume_job, resume_execution, resume_subtitle_job = [
            str(uuid.uuid4()) for _ in range(5)
        ]
        resume_source_bytes = json.dumps(
            [{"start": 0.0, "end": 1.0, "text": "Original subtitle cue"}]
        ).encode()
        resume_source_digest = hashlib.sha256(resume_source_bytes).hexdigest()
        resume_source_key = (
            f"sub/{resume_task}/segments_{resume_source_digest[:16]}_0123456789ab.json"
        )
        resume_source_path = storage_root / resume_source_key
        resume_source_path.parent.mkdir(parents=True, exist_ok=True)
        resume_source_path.write_bytes(resume_source_bytes)
        resume_srt_key = f"v2/sub/{resume_task}/{resume_subtitle_job}/subtitle.srt"
        resume_srt_path = storage_root / resume_srt_key
        resume_srt_path.parent.mkdir(parents=True, exist_ok=True)
        resume_srt_path.write_text(
            "1\n00:00:00,000 --> 00:00:01,000\nResumed subtitle\n"
        )
        resume_plan = {
            "original_job": str(uuid.uuid4()),
            "video": {"key": key, "sha256": digest},
            "source": {"key": resume_source_key, "sha256": resume_source_digest},
            "final_segments": None,
            "original_translated": True,
        }
        resume_config = {
            "subtitle_resume_plan": resume_plan,
            "render": {"burn_in": False, "soft_sub": True},
        }
        resume_result = {
            "subtitle_resume_plan": resume_plan,
            "srt_key": resume_srt_key,
            "ass_key": None,
        }
        resume_srt_digest = hashlib.sha256(resume_srt_path.read_bytes()).hexdigest()
        resume_srt_size = resume_srt_path.stat().st_size
        newer_input_digest = hashlib.sha256(newer_input_fixture).hexdigest()
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{resume_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at) values
                (gen_random_uuid(),'{resume_task}','video_raw','{key}','{digest}',{len(input_fixture)},now()-interval '1 minute'),
                (gen_random_uuid(),'{resume_task}','video_raw','claim-fixture/newer-input.mp4','{newer_input_digest}',{len(newer_input_fixture)},now()),
                (gen_random_uuid(),'{resume_task}','segments_json','{resume_source_key}','{resume_source_digest}',{len(resume_source_bytes)},now()),
                (gen_random_uuid(),'{resume_task}','subtitle_srt','{resume_srt_key}','{resume_srt_digest}',{resume_srt_size},now());
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{resume_flow}','{resume_task}',1,'render','running','{json.dumps(resume_config)}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket,result) values
                ('{resume_subtitle_job}','{resume_task}','{resume_flow}',1,'subtitle','{resume_subtitle_job}','succeeded','{resume_subtitle_job}','{json.dumps(resume_result)}'),
                ('{resume_job}','{resume_task}','{resume_flow}',1,'render','{resume_job}','awaiting','{resume_execution}',null);
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{resume_execution}','{resume_job}','{resume_flow}','{resume_task}','queued',0,'noop','{{}}')"""
        )
        resume_claim = call(claim, req, k)
        assert resume_claim["execution"]["id"] == resume_execution
        resume_spec = resume_claim["render_spec"]
        assert resume_spec["mode"] == "soft_sub"
        assert resume_spec["request"]["input_key"] == key
        assert [a["role"] for a in resume_spec["artifacts"]] == ["input", "srt"]
        assert resume_spec["artifacts"][0]["sha256"] == digest
        assert resume_spec["artifacts"][1]["sha256"] == resume_srt_digest
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{resume_execution}'"
        )

        bad_task, bad_flow, bad_job, bad_execution, bad_subtitle_job = [
            str(uuid.uuid4()) for _ in range(5)
        ]
        bad_srt_key = f"v2/sub/{bad_task}/{bad_subtitle_job}/subtitle.srt"
        bad_srt_path = storage_root / bad_srt_key
        bad_srt_path.parent.mkdir(parents=True, exist_ok=True)
        bad_srt_path.write_text("1\n00:00:00,000 --> 00:00:01,000\nBad resume\n")
        bad_source_key = (
            f"sub/{bad_task}/segments_{resume_source_digest[:16]}_0123456789ab.json"
        )
        bad_source_path = storage_root / bad_source_key
        bad_source_path.parent.mkdir(parents=True, exist_ok=True)
        bad_source_path.write_bytes(resume_source_bytes)
        bad_plan = dict(resume_plan)
        bad_plan["video"] = {"key": key, "sha256": "0" * 64}
        bad_plan["source"] = {
            "key": bad_source_key,
            "sha256": resume_source_digest,
        }
        bad_config = {
            "subtitle_resume_plan": bad_plan,
            "render": {"burn_in": False, "soft_sub": True},
        }
        bad_result = {
            "subtitle_resume_plan": bad_plan,
            "srt_key": bad_srt_key,
            "ass_key": None,
        }
        bad_srt_digest = hashlib.sha256(bad_srt_path.read_bytes()).hexdigest()
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{bad_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values
                (gen_random_uuid(),'{bad_task}','video_raw','{key}','{digest}',{len(input_fixture)}),
                (gen_random_uuid(),'{bad_task}','segments_json','{bad_source_key}','{resume_source_digest}',{len(resume_source_bytes)}),
                (gen_random_uuid(),'{bad_task}','subtitle_srt','{bad_srt_key}','{bad_srt_digest}',{bad_srt_path.stat().st_size});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{bad_flow}','{bad_task}',1,'render','running','{json.dumps(bad_config)}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket,result) values
                ('{bad_subtitle_job}','{bad_task}','{bad_flow}',1,'subtitle','{bad_subtitle_job}','succeeded','{bad_subtitle_job}','{json.dumps(bad_result)}'),
                ('{bad_job}','{bad_task}','{bad_flow}',1,'render','{bad_job}','awaiting','{bad_execution}',null);
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{bad_execution}','{bad_job}','{bad_flow}','{bad_task}','queued',0,'noop','{{}}')"""
        )
        call(claim, req, k, 409)
        assert sql(f"select state from vr2_render_executions where id='{bad_execution}'") == "queued"
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{bad_execution}'"
        )

        explicit_task, explicit_flow, explicit_job, explicit_execution, explicit_subtitle_job = [
            str(uuid.uuid4()) for _ in range(5)
        ]
        explicit_srt_key = (
            f"v2/sub/{explicit_task}/{explicit_subtitle_job}/subtitle.srt"
        )
        explicit_srt_path = storage_root / explicit_srt_key
        explicit_srt_path.parent.mkdir(parents=True, exist_ok=True)
        explicit_srt_path.write_text(
            "1\n00:00:00,000 --> 00:00:01,000\nExplicit publication subtitle\n"
        )
        explicit_srt_digest = hashlib.sha256(explicit_srt_path.read_bytes()).hexdigest()
        explicit_input_key = "claim-fixture/explicit-pinned.mp4"
        explicit_input_path = storage_root / explicit_input_key
        explicit_input_path.write_bytes(input_fixture)
        explicit_input_digest = hashlib.sha256(explicit_input_path.read_bytes()).hexdigest()
        explicit_config = {
            "after_render_input": {
                "key": explicit_input_key,
                "sha256": explicit_input_digest,
            },
            "after_render_publish": {"platforms": ["bilibili"]},
            "auto_publish": True,
            "auto_publish_platforms": ["bilibili"],
            "auto_dub_p2": False,
            "render": {"burn_in": False, "soft_sub": True},
            "subtitle_resume_plan": resume_plan,
        }
        explicit_result = {
            "srt_key": explicit_srt_key,
            "ass_key": None,
            "subtitle_resume_plan": resume_plan,
        }
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{explicit_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at)
            values
                (gen_random_uuid(),'{explicit_task}','video_raw','{key}','{digest}',{len(input_fixture)},now()-interval '1 minute'),
                (gen_random_uuid(),'{explicit_task}','video_raw','{explicit_input_key}','{explicit_input_digest}',{len(input_fixture)},now()),
                (gen_random_uuid(),'{explicit_task}','subtitle_srt','{explicit_srt_key}','{explicit_srt_digest}',{explicit_srt_path.stat().st_size},now());
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{explicit_flow}','{explicit_task}',1,'render','running','{json.dumps(explicit_config)}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket,result) values
                ('{explicit_subtitle_job}','{explicit_task}','{explicit_flow}',1,'subtitle','{explicit_subtitle_job}','succeeded','{explicit_subtitle_job}','{json.dumps(explicit_result)}'),
                ('{explicit_job}','{explicit_task}','{explicit_flow}',1,'render','{explicit_job}','awaiting','{explicit_execution}',null);
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{explicit_execution}','{explicit_job}','{explicit_flow}','{explicit_task}','queued',0,'noop','{{}}')"""
        )
        explicit_claim = call(claim, req, k)
        assert explicit_claim["execution"]["id"] == explicit_execution
        explicit_spec = explicit_claim["render_spec"]
        assert explicit_spec["mode"] == "soft_sub"
        assert sql(f"select mode from render_executions where id='{explicit_execution}'") == "soft_sub"
        assert explicit_spec["request"]["input_key"] == explicit_input_key
        assert explicit_spec["request"]["srt_key"] == explicit_srt_key
        assert [a["role"] for a in explicit_spec["artifacts"]] == ["input", "srt"]
        assert explicit_spec["artifacts"][0]["sha256"] == explicit_input_digest
        assert explicit_spec["artifacts"][1]["sha256"] == explicit_srt_digest
        sql(
            f"""update vr2_render_executions set state='canceled',lease_until=null
            where id='{explicit_execution}';
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at)
            values(gen_random_uuid(),'{explicit_task}','video_raw','claim-fixture/newer-input.mp4',
                '{newer_input_digest}',{len(newer_input_fixture)},now()+interval '1 minute');
            update vr2_render_executions set state='queued',attempt=0,worker_id=null,
                fence_token=null,lease_until=null,render_spec='{{}}'::jsonb
            where id='{explicit_execution}'"""
        )
        call(claim, req, k, 409)
        assert sql(
            f"select state from vr2_render_executions where id='{explicit_execution}'"
        ) == "queued"
        sql(
            f"""delete from assets where task_id='{explicit_task}'
            and storage_key='claim-fixture/newer-input.mp4';
            update vr2_render_executions set state='queued',attempt=0,worker_id=null,
                fence_token=null,lease_until=null,render_spec='{{}}'::jsonb
            where id='{explicit_execution}'"""
        )
        explicit_input_path.write_bytes(newer_input_fixture)
        call(claim, req, k, 409)
        assert sql(
            f"select state from vr2_render_executions where id='{explicit_execution}'"
        ) == "queued"
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{explicit_execution}'"
        )
        explicit_input_path.write_bytes(input_fixture)

        no_receipt_task, no_receipt_flow, no_receipt_job, no_receipt_execution = [
            str(uuid.uuid4()) for _ in range(4)
        ]
        no_receipt_config = {
            k: v for k, v in explicit_config.items() if k != "subtitle_resume_plan"
        }
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner)
            values('{no_receipt_task}','local','own','subtitle_ready','rust');
            insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
            values(gen_random_uuid(),'{no_receipt_task}','video_raw','{explicit_input_key}','{explicit_input_digest}',{len(input_fixture)});
            insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration)
            values('{no_receipt_flow}','{no_receipt_task}',1,'render','running','{json.dumps(no_receipt_config)}');
            insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket)
            values('{no_receipt_job}','{no_receipt_task}','{no_receipt_flow}',1,'render','{no_receipt_job}','awaiting','{no_receipt_execution}');
            insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec)
            values('{no_receipt_execution}','{no_receipt_job}','{no_receipt_flow}','{no_receipt_task}','queued',0,'noop','{{}}')"""
        )
        call(claim, req, k, 409)
        assert sql(
            f"select state from vr2_render_executions where id='{no_receipt_execution}'"
        ) == "queued"
        sql(
            f"update vr2_render_executions set state='canceled',lease_until=null where id='{no_receipt_execution}'"
        )

        t3, f3, j3, e3 = [str(uuid.uuid4()) for _ in range(4)]
        subtitle_key = "claim-fixture/subtitles.srt"
        subtitle_digest = hashlib.sha256((storage_root / subtitle_key).read_bytes()).hexdigest()
        render_config = json.dumps({"render": {"burn_in": False, "soft_sub": True}})
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner) values('{t3}','local','own','subtitle_ready','rust');
        insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values
            (gen_random_uuid(),'{t3}','video_raw','{key}','{digest}',{len(input_fixture)}),
            (gen_random_uuid(),'{t3}','subtitle_srt','{subtitle_key}','{subtitle_digest}',{(storage_root / subtitle_key).stat().st_size});
        insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration) values('{f3}','{t3}',1,'render','running','{render_config}');
        insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket) values('{j3}','{t3}','{f3}',1,'render','{j3}','awaiting','{e3}');
        insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec) values('{e3}','{j3}','{f3}','{t3}','queued',0,'noop','{{}}')"""
        )
        soft = call(claim, req, k)
        assert soft["execution"]["id"] == e3
        assert soft["render_spec"]["mode"] == "soft_sub"
        assert [a["role"] for a in soft["render_spec"]["artifacts"]] == ["input", "srt"]
        assert soft["render_spec"]["artifacts"][1]["sha256"] == subtitle_digest
        sql(f"update vr2_render_executions set state='canceled',lease_until=null where id='{e3}'")
        t4, f4, j4, e4, subtitle_job = [str(uuid.uuid4()) for _ in range(5)]
        receipt_key = f"v2/sub/{t4}/{subtitle_job}/subtitle.srt"
        receipt_path = storage_root / receipt_key
        receipt_path.parent.mkdir(parents=True, exist_ok=True)
        receipt_path.write_text("1\n00:00:00,000 --> 00:00:01,000\nReceipt subtitle\n")
        receipt_digest = hashlib.sha256(receipt_path.read_bytes()).hexdigest()
        receipt_config = json.dumps({"render": {"burn_in": False, "soft_sub": True}})
        receipt_json = json.dumps({"srt_key": receipt_key, "ass_key": None})
        sql(
            f"""insert into tasks(id,source_type,source_license,status,runtime_owner) values('{t4}','local','own','subtitle_ready','rust');
        insert into assets(id,task_id,kind,storage_key,sha256,size_bytes) values
            (gen_random_uuid(),'{t4}','video_raw','{key}','{digest}',{len(input_fixture)}),
            (gen_random_uuid(),'{t4}','subtitle_srt','{receipt_key}','{receipt_digest}',{receipt_path.stat().st_size});
        insert into vr2_workflows(id,task_id,generation,current_stage,state,configuration) values('{f4}','{t4}',1,'render','running','{receipt_config}');
        insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,external_ticket,result) values
            ('{subtitle_job}','{t4}','{f4}',1,'subtitle','{subtitle_job}','succeeded','{subtitle_job}','{receipt_json}'),
            ('{j4}','{t4}','{f4}',1,'render','{j4}','awaiting','{e4}',null);
        insert into vr2_render_executions(id,job_id,workflow_id,task_id,state,attempt,mode,render_spec) values('{e4}','{j4}','{f4}','{t4}','queued',0,'noop','{{}}')"""
        )
        receipt = call(claim, req, k)
        assert receipt["execution"]["id"] == e4
        assert receipt["render_spec"]["request"]["srt_key"] == receipt_key
        assert receipt["render_spec"]["artifacts"][1]["sha256"] == receipt_digest

        fail_task, fail_flow, fail_job, fail_execution, fail_fence = native_failure_case(w)
        fail_path = base + "executions/" + fail_execution + "/fail"
        call(fail_path, {"fence_token": "wrong-fence", "error": "renderer error"}, k, 409)
        call(fail_path, {"fence_token": fail_fence, "error": " \u00a0\t "}, k, 422)
        retry = call(fail_path, {"fence_token": fail_fence, "error": "temporary renderer error"}, k)
        assert retry["state"] == "queued"
        assert retry["worker_id"] is None and retry["fence_token"] == ""
        assert retry["lease_until"] is None and retry["render_job_id"] == fail_job
        assert sql(f"select state from vr2_jobs where id='{fail_job}'") == "awaiting"
        assert sql(f"select state from vr2_workflows where id='{fail_flow}'") == "running"

        p2_task, p2_flow, p2_job, p2_execution, p2_fence = native_failure_case(
            w, stage="dubbing", attempt=5, mode="dub_burn_in"
        )
        p2_reply = call(
            base + "executions/" + p2_execution + "/fail",
            {"fence_token": p2_fence, "error": "P2 render failed"},
            k,
        )
        assert p2_reply["state"] == "failed" and p2_reply["lease_until"] is None
        assert sql(f"select state from vr2_jobs where id='{p2_job}'") == "failed"
        assert sql(f"select state from vr2_workflows where id='{p2_flow}'") == "failed"
        assert sql(f"select status::text from tasks where id='{p2_task}'") == "failed"
        assert sql(
            f"select count(*) from workflow_events where workflow_id='{p2_flow}' and kind='render.remote_failed'"
        ) == "1"

        repeated_errors = [
            "remote  engine failure",
            "remote\tengine failure",
            "remote\nengine  failure",
        ]
        repeated_ids = []
        for repeated_error in repeated_errors:
            task_id, flow_id, job_id, execution_id, fence = native_failure_case(
                w, attempt=5
            )
            repeated_ids.append((task_id, flow_id, job_id, execution_id))
            failed = call(
                base + "executions/" + execution_id + "/fail",
                {"fence_token": fence, "error": repeated_error},
                k,
            )
            assert failed["state"] == "failed"
        assert sql(
            "select value_json->>'paused' from app_settings where key='workflow.global_pause'"
        ) == "true"
        for task_id, flow_id, job_id, execution_id in repeated_ids:
            assert sql(f"select state from vr2_jobs where id='{job_id}'") == "failed"
            assert sql(f"select state from vr2_workflows where id='{flow_id}'") == "failed"
            assert sql(
                f"select count(*) from workflow_events where workflow_id='{flow_id}' and kind='render.remote_failed'"
            ) == "1"
    assert call(a + "cancel", None, k)["cancel_requested"]
    call(a + "heartbeat", d1, k, 409)
    call(base + str(uuid.uuid4()) + "/heartbeat", d, k, 401)
    call(
        "/api/v1/render-management/workers/" + w + "/revoke-credential",
        {},
        admin,
        200 if prefix else 404,
    )
    sql(f"update render_workers set enabled=false where id='{w}'")
    call(h, d, k, 401)
    print(engine, "PASS")
path = "/api/render-workers/v1/local-enroll"
del data["enrollment_token"]
call(path, data, "bad", 401)
assert call(path, data, bootstrap)["worker"]["labels"]["local"]
print("local PASS")
