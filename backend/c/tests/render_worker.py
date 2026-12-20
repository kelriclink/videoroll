"""Run only against a disposable videoroll-worker-test PostgreSQL container and C API."""

import uuid, hashlib, subprocess, json, urllib.request as u, urllib.error
import os

admin = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
bootstrap = os.environ["ADMIN_BOOTSTRAP_SECRET"]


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


def call(path, data=None, auth="", expected=200):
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
    )
    try:
        r = u.urlopen(req, timeout=4)
    except urllib.error.HTTPError as e:
        r = e
    b = json.load(r)
    assert r.status == expected, (path, r.status, b.get("detail"))
    return b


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
        from concurrent.futures import ThreadPoolExecutor

        claim = base + w + "/claim"
        req = dict(
            available_slots=1, accepted_transfer_modes=["http"], available_encoders=[]
        )
        call(claim, req, "0" * 64, 401)
        call(claim, dict(req, available_encoders=["a" * 81]), k, 400)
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
        call(h, d, k)
        call("/api/v1/render-management/executions/" + e + "/requeue", {}, admin)
        assert sql(f"select active_jobs from render_workers where id='{w}'") == "0"
    else:
        sql(f"update render_executions set state='canceled' where id='{e}'")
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
