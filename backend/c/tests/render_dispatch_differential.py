#!/usr/bin/env python3
"""Run actual Rust and C remote-render dispatch on the same isolated database."""
import json
from pathlib import Path
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import NAMESPACE_OID, uuid4, uuid5

import source_recovery_differential as f
from native_subtitle_snapshot_differential import fixture, hash_, rewrite, setting, sql
from subtitle_snapshot_tick import tick


def seed(root, env, raw_video, config=None, export=True, priority=None):
    x = fixture(root, export)
    task, workflow, _ = x["ids"]
    raw = root / x["raw"]
    raw.parent.mkdir(parents=True, exist_ok=True)
    raw.hardlink_to(raw_video)
    digest = hash_(raw_video.read_bytes())
    x["meta"]["source_video_sha256"] = digest
    rewrite(x, x["seg"], json.dumps(x["meta"], ensure_ascii=False).encode())
    sql(f"UPDATE assets SET sha256='{digest}',size_bytes={raw.stat().st_size} "
        f"WHERE task_id='{task}' AND kind='video_raw'")
    if priority is not None:
        sql(f"UPDATE tasks SET priority={int(priority)} WHERE id='{task}'")
    assert tick(env, x) == "settled"
    if config:
        sql(f"UPDATE vr2_workflows SET configuration=configuration||{f.literal(json.dumps(config))}::jsonb WHERE id='{workflow}'")
    x["render"] = sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{workflow}' AND stage='render'")
    x["prepared"] = f"v2/render/{task}/{x['render']}/subtitle-layout-v2.ass"
    x["root"] = root
    return x


def dispatch(env, x, expected="dispatched"):
    run = subprocess.run([str(f.C), "render-dispatch-tick", *x["ids"][:2]],
                         env=env, capture_output=True, text=True, timeout=45)
    if expected is None:
        assert run.returncode == 1, run
        return run.stderr
    assert run.returncode == 0 and run.stdout.strip() == expected, run


def rust_dispatch(env, x):
    # trial-worker deliberately rejects remote rendering. Use the production
    # scheduler against this disposable database, with only one ready job.
    proc = subprocess.Popen([str(f.RUST), "worker"], env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(150):
            if job_state(x)[0] == "awaiting":
                return
            if proc.poll() is not None:
                raise AssertionError(proc.communicate())
            time.sleep(.1)
        raise AssertionError(job_state(x))
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate(timeout=5)


def job_state(x):
    return json.loads(sql(f"SELECT jsonb_build_array(state,attempts,external_ticket,last_error,"
                          f"lease_token,lease_until)::text FROM vr2_jobs WHERE id='{x['render']}'"))


def receipt(x):
    task, workflow, _ = x["ids"]
    render = x["render"]
    ticket = str(uuid5(NAMESPACE_OID, "VideoRoll-v2-remote-render:" + render))
    assert job_state(x) == ["awaiting", 1, ticket, None, None, None], job_state(x)
    details = json.loads(sql(f"SELECT details::text FROM workflow_events WHERE job_id='{render}' AND kind='job.awaiting'"))
    assert details == {"ticket": ticket}, details
    e = json.loads(sql(f"SELECT jsonb_build_array(id,task_id,workflow_id,state,attempt,runtime_engine,render_spec)::text "
                       f"FROM render_executions WHERE job_id='{render}'"))
    assert e[:6] == [ticket, task, workflow, "queued", 0, "rust-v2"], e
    key = x["prepared"]
    file = x["root"] / key
    if file.exists():
        data = file.read_bytes()
        sha = hash_(data)
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND storage_key='{key}' "
                   f"AND sha256='{sha}' AND size_bytes={len(data)}") == "1"
        assert sql(f"SELECT count(*) FROM storage_objects WHERE storage_key='{key}' AND state='live' "
                   f"AND checksum_sha256='{sha}' AND size_bytes={len(data)} AND retain_until>now()") == "1"
        assert sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key='{key}' "
                   f"AND owner_id='{workflow}' AND owner_type='workflow' AND role='subtitle_ass'") == "1"
        assert sql(f"SELECT count(*) FROM subtitles WHERE task_id='{task}' AND storage_key='{key}' "
                   f"AND version=2 AND format='ass' AND language='zh'") == "1"
    else:
        data = None
    return e[6], data


def worker_request(port, path, payload=None, credential=None, status=200, **headers):
    if credential:
        headers["Authorization"] = "Bearer " + credential
    if isinstance(payload, dict):
        payload = json.dumps(payload).encode()
        headers["Content-Type"] = "application/json"
    req = Request(f"http://127.0.0.1:{port}/render-workers/v1/{path}", payload, headers)
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as exc:
        response = exc
    with response:
        body = response.read()
        assert response.status == status, (path, response.status, body[:500])
        return json.loads(body) if response.headers.get_content_type() == "application/json" else body


def worker_roundtrip(port, x):
    enroll = uuid4().hex + uuid4().hex
    sql("INSERT INTO render_worker_enrollments(id,token_hash,runtime_engine,expires_at) "
        f"VALUES(gen_random_uuid(),'{hash_(enroll.encode())}','rust-v2',now()+interval '5 minutes')")
    worker = worker_request(port, "enroll", {"name": "isolated-render", "worker_key": str(uuid4()),
                            "platform": "linux", "enrollment_token": enroll})
    credential = worker["credential"]
    claim = worker_request(port, worker["worker"]["id"] + "/claim", {
        "available_slots": 1, "accepted_transfer_modes": ["http"], "available_encoders": []}, credential)
    execution = claim["execution"]
    assert execution["id"] == job_state(x)[2], claim
    spec = claim["render_spec"]
    assert spec["mode"] == "burn_in" and spec["request"]["native_profile_frozen"] is True, spec
    base = f"executions/{execution['id']}"
    raw = (x["root"] / x["raw"]).read_bytes()
    ass = (x["root"] / x["prepared"]).read_bytes()
    assert worker_request(port, base + "/artifacts/input", credential=credential, Range="bytes=2-8", status=206) == raw[2:9]
    subtitle = next(a for a in spec["artifacts"] if a["storage_key"] == x["prepared"])
    assert worker_request(port, base + "/artifacts/" + subtitle["role"], credential=credential) == ass
    fence = execution["fence_token"]
    output = x["root"] / "render-worker-output.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-i", str(x["root"] / x["raw"]),
                    "-vf", "ass=" + str(x["root"] / x["prepared"]), "-threads", "1", "-c:v", "libx264",
                    str(output)], check=True, timeout=20)
    body = output.read_bytes()
    boundary = uuid4().hex
    multipart = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"output.mp4\"\r\n"
                 "Content-Type: video/mp4\r\n\r\n").encode() + body + (
                 f"\r\n--{boundary}\r\nContent-Disposition: form-data; name=\"fence_token\"\r\n\r\n"
                 f"{fence}\r\n--{boundary}--\r\n").encode()
    asset = worker_request(port, base + "/output", multipart, credential,
                           **{"Content-Type": "multipart/form-data; boundary=" + boundary})
    assert asset["sha256"] == hash_(body) and (x["root"] / asset["storage_key"]).read_bytes() == body
    complete = {"fence_token": fence, "output_asset_id": asset["id"], "output": {}}
    for _ in range(2):
        assert worker_request(port, base + "/complete", complete, credential)["state"] == "completed"
    worker_request(port, base + "/complete", dict(complete, fence_token="obsolete-fence"), credential, 409)
    assert job_state(x)[0] == "succeeded"
    assert sql(f"SELECT result_json->>'asset_id' FROM operation_inbox WHERE id='{x['render']}'") == asset["id"]
    assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{x['ids'][1]}'") == "dubbing"
    print("PASS C dispatch, Worker HTTP claim, range download, FFmpeg, upload, complete and replay")


def dispatch_recovery(remote, env, root, raw):
    legacy = []
    for name, run_dispatch in (("rust", rust_dispatch), ("c", dispatch)):
        x = seed(root, env, raw)
        task, _, sub = x["ids"]
        key = f"legacy/{task}/external.ass"
        ass = root / key
        ass.parent.mkdir(parents=True)
        ass.write_bytes((root / x["ass"]).read_bytes())
        sql(f"UPDATE vr2_jobs SET result='{{}}' WHERE id='{sub}';"
            f"UPDATE assets SET sha256=NULL,size_bytes=NULL WHERE task_id='{task}' AND kind='video_raw';"
            "INSERT INTO assets(id,task_id,kind,storage_key) "
            f"VALUES(gen_random_uuid(),'{task}','subtitle_ass','{key}')")
        run_dispatch(remote, x)
        legacy.append(receipt(x))
        assert legacy[-1][1] is None and ass.exists(), name
    assert legacy[0] == legacy[1]
    print("PASS historical external ASS is kept and raw identity may be absent")

    x = seed(root, env, raw)
    job = x["render"]
    sql(f"UPDATE vr2_jobs SET state='running',attempts=1,lease_token=gen_random_uuid(),"
        f"lease_until=now()-interval '1 minute' WHERE id='{job}'")
    with ThreadPoolExecutor(4) as pool:
        commands = [pool.submit(subprocess.run, [str(f.C), "render-dispatch-tick", *x["ids"][:2]],
                    env=remote, capture_output=True, text=True, timeout=45) for _ in range(4)]
    runs = [cmd.result() for cmd in commands]
    assert all(r.returncode == 0 for r in runs), runs
    assert sorted(r.stdout.strip() for r in runs) == ["dispatched", "idle", "idle", "idle"], runs
    assert job_state(x)[:2] == ["awaiting", 2]
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.awaiting'") == "1"
    sql(f"UPDATE render_executions SET state='canceled' WHERE job_id='{job}';"
        f"UPDATE vr2_jobs SET state='pending',external_ticket=NULL WHERE id='{job}'")
    assert "cannot revive a terminal execution" in dispatch(remote, x, None)
    assert sql(f"SELECT state FROM render_executions WHERE job_id='{job}'") == "canceled"
    assert job_state(x)[:3] == ["pending", 3, None]
    print("PASS expired lease is reclaimed once under contention and terminal execution is fenced")

    x = seed(root, env, raw)
    job = x["render"]
    sql("CREATE FUNCTION fixture_break_dispatch() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN RAISE EXCEPTION 'simulated dispatch database failure'; END $$; "
        "CREATE TRIGGER fixture_break_dispatch BEFORE INSERT ON render_executions FOR EACH ROW "
        "EXECUTE FUNCTION fixture_break_dispatch()")
    try:
        error = dispatch(remote, x, None)
        assert "render-dispatch-tick:" in error, error
        state = job_state(x)
        assert state[:4] == ["running", 1, None, None] and state[4], state
        assert not (root / x["prepared"]).exists()
    finally:
        sql("DROP TRIGGER fixture_break_dispatch ON render_executions; DROP FUNCTION fixture_break_dispatch()")
    print("PASS retryable database error keeps lease and does not commit partial output")


def run(root, db):
    env = f.env_for(root, db)
    remote = dict(env, VIDEOROLL_V2_REMOTE_RENDER="true")
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "primary_font_scale_percent": 105, "video_crf": 20})
    setting("workflow.global_pause", {"paused": False})
    raw = root / "sample.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=360x640:d=3",
                    "-threads", "1", "-c:v", "mpeg4", str(raw)], check=True, timeout=15)
    for name, config, export, expect_ass in (
        ("bilingual", {"render": {"secondary_font_scale_percent": 85}}, True, True),
        ("SRT only", {}, False, True),
        ("soft subtitles", {"render": {"burn_in": False, "soft_sub": True}}, True, False),
        ("UI runtime profile", {"standalone_subtitle_runtime_profile": True}, False, True),
    ):
        left = seed(root, env, raw, config, export)
        rust_dispatch(remote, left)
        right = seed(root, env, raw, config, export)
        dispatch(remote, right)
        expected, actual = receipt(left), receipt(right)
        assert expected == actual and bool(actual[1]) == expect_ass, (name, expected[0], actual[0])
        dispatch(remote, right, "idle")
        assert receipt(right) == actual
        print("PASS", name, "Rust/C frozen profile, ASS bytes, durable ticket, replay")
    x = seed(root, env, raw)
    setting("workflow.global_pause", {"paused": True})
    dispatch(remote, x, "idle")
    assert job_state(x) == ["pending", 0, None, None, None, None]
    setting("workflow.global_pause", {"paused": False})
    (root / x["key"]).write_bytes(b"mutated")
    error = dispatch(remote, x, None)
    assert "checksum or size changed" in error, error
    assert job_state(x)[:3] == ["pending", 1, None]
    assert not (root / x["prepared"]).exists()
    assert sql(f"SELECT count(*) FROM render_executions WHERE job_id='{x['render']}'") == "0"
    print("PASS pause preserves attempt budget and corrupt subtitle cannot dispatch")
    # Make previous fixture jobs ineligible before starting another Rust scheduler.
    sql(f"UPDATE vr2_jobs SET available_at=now()+interval '1 day' WHERE id='{x['render']}'")
    dispatch_recovery(remote, env, root, raw)
    sql("UPDATE render_executions SET state='canceled' WHERE state='queued'; "
        "UPDATE vr2_jobs SET lease_until=now()-interval '1 minute' WHERE state='running' AND stage='render'")
    x = seed(root, env, raw)
    dispatch(remote, x)
    api = f.start(f.C, root, db)
    try:
        worker_roundtrip(api[2], x)
    finally:
        f.stop(api)


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-render-dispatch-") as work:
            run(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)
