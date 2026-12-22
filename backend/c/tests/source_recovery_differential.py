#!/usr/bin/env python3
"""Compare recovery admission against Rust; exercise admitted cases with Rust Worker."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

ROOT = Path(__file__).resolve().parents[3]
C = Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",
                        ROOT / "backend/c/.deps/cmake-debug/videoroll-c"))
RUST = Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"])
CONTAINER = "videoroll-c-recovery-test-" + secrets.token_hex(5)
PASSWORD, TOKEN = secrets.token_hex(16), secrets.token_hex(32)
created = False


def sh(*args, **kw):
    return subprocess.check_output(args, text=True, **kw).strip()


def sql(q):
    return sh("docker", "exec", CONTAINER, "psql", "-U", "postgres",
              "-Atq", "-v", "ON_ERROR_STOP=1", "-c", q)


def literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def initialize():
    global created
    sh("docker", "run", "-d", "--pull=never", "--name", CONTAINER,
       "-p", "127.0.0.1::5432", "-e", "POSTGRES_PASSWORD=" + PASSWORD,
       "pgvector/pgvector:pg18")
    created = True
    for _ in range(120):
        if subprocess.run(["docker", "exec", CONTAINER, "pg_isready", "-h", "127.0.0.1", "-U", "postgres"],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            break
        time.sleep(.25)
    else:
        raise RuntimeError("disposable database not ready")
    files = [ROOT / "rust/tests/bootstrap_legacy_for_integration.sql",
             *sorted((ROOT / "rust/migrations").glob("*.sql"))]
    for file in files:
        with file.open("rb") as source:
            result = subprocess.run(["docker", "exec", "-i", CONTAINER, "psql", "-U", "postgres",
                "-q", "-v", "ON_ERROR_STOP=1"], stdin=source, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE)
        if result.returncode:
            raise RuntimeError((file.name, result.stderr.decode(errors="replace")[-2000:]))
    port = sh("docker", "port", CONTAINER, "5432/tcp").splitlines()[0].rsplit(":", 1)[1]
    return f"postgresql://postgres:{PASSWORD}@127.0.0.1:{port}/postgres"


def env_for(root, db):
    return {"PATH": os.environ["PATH"], "HOME": str(root),
            "DATABASE_URL": db, "VIDEOROLL_V2_STORAGE_ROOT": str(root),
            "VIDEOROLL_V2_INTERNAL_TOKEN": TOKEN, "VIDEOROLL_V2_YT_DLP": "/bin/false",
            "VIDEOROLL_V2_WORKERS": "1", "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI": "false",
            "VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH": "false", "VIDEOROLL_V2_ENABLE_SAU_PUBLISH": "false",
            "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP": "false"}


def request(port, path, method="GET"):
    req = Request(f"http://127.0.0.1:{port}{path}",
                  data=b"{}" if method == "POST" else None, method=method,
                  headers={"x-videoroll-v2-internal-token": TOKEN, "content-type": "application/json"})
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as e:
        response = e
    with response:
        return response.status, json.load(response)


def start(binary, root, db):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = dict(env_for(root, db), VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
    log = (root / (binary.name + ".log")).open("wb")
    proc = subprocess.Popen([str(binary), "api"], env=env, stdout=log, stderr=log)
    for _ in range(100):
        if proc.poll() is not None:
            log.close()
            raise RuntimeError((root / (binary.name + ".log")).read_text()[-2000:])
        try:
            if request(port, "/health")[0] == 200:
                return proc, log, port
        except OSError:
            pass
        time.sleep(.1)
    stop((proc, log, port))
    raise RuntimeError("isolated API startup timeout")


def stop(instance):
    proc, log, _ = instance
    proc.terminate()
    try:
        proc.wait(timeout=8)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    log.close()


def seed(root, sha, size, label="good", *, task_state="downloaded", flow_state="failed",
         checksum=True, receipt=True, mismatch=False, size_mismatch=False,
         history=False, legacy=False, license_name="authorized", object_state=None,
         deleting_workdir=False, empty=False, invalid_key=False):
    task, flow, job, asset = [str(uuid4()) for _ in range(4)]
    key = f"v2/raw/{task}/native/source.mp4" if not invalid_key else f"raw/{task}/source.mp4"
    result = {"storage_key": key, "sha256": ("f"*64 if mismatch else sha),
              "size_bytes": size + int(size_mismatch)} if receipt else {}
    sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,priority)"
        f" VALUES('{task}','youtube','https://youtu.be/0123456789A','{license_name}',"
        f"'{task_state}','rust',100);"
        f"INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration)"
        f" VALUES('{flow}','{task}','{flow_state}',1,'download',"
        f"'{{\"auto_publish\":true,\"after_render_publish\":{{\"platform\":\"bilibili\"}}}}');"
        f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,"
        f"generation,status,result_json,completed_at) VALUES('{job}','fixture:{job}','rust-v2',"
        f"'{flow}','{task}','download',1,'succeeded',{literal(json.dumps(result))}::jsonb,now());"
        f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        f" VALUES('{asset}','{task}','video_raw',{literal(key)},"
        f"{literal(sha) if checksum else 'NULL'},{size})")
    if history:
        sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,external_id)"
            f" VALUES('{uuid4()}','{task}','bilibili','published','BVfixture','BVfixture')")
    if legacy:
        sql(f"INSERT INTO operation_inbox(id,operation_key,status)"
            f" VALUES('{uuid4()}','youtube-download:{task}','processing')")
    if object_state:
        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
            f" VALUES({literal(key)},'{sha}',{size},'{object_state}',now()+interval '2 days')")
    if deleting_workdir:
        sql(f"INSERT INTO storage_workdirs(path_key,task_id,workflow_id,state,due_at)"
            f" VALUES('v2/raw/{task}','{task}','{flow}','deleting',now())")
    if empty:
        file = root / key
        file.parent.mkdir(parents=True, exist_ok=True)
        file.touch()
    return dict(task=task, flow=flow, job=job, asset=asset, key=key, label=label)


def post(port, case, action):
    return request(port, f"/api/v1/tasks/{case['task']}/actions/{action}", "POST")


def normalize(data, case):
    value = json.dumps(data, sort_keys=True)
    for key in ("task","flow","job","asset"):
        value = value.replace(case[key], "fixture-" + key)
    return json.loads(value)


def snapshot(case):
    task, key = case["task"], case["key"]
    raw = sql(f"""SELECT jsonb_build_object(
      'task_status',(SELECT status::text FROM tasks WHERE id='{task}'),
      'flows',(SELECT jsonb_agg(jsonb_build_object('generation',generation,'state',state,'configuration',configuration)
            ORDER BY generation) FROM vr2_workflows WHERE task_id='{task}'),
      'jobs',(SELECT jsonb_agg(jsonb_build_object('generation',generation,'state',state,'max_attempts',max_attempts,'stage',stage,
            'result',result) ORDER BY generation,stage) FROM vr2_jobs WHERE task_id='{task}'),
      'assets',(SELECT jsonb_agg(jsonb_build_object('id',id,'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes))
            FROM assets WHERE task_id='{task}'),
      'pins',(SELECT count(*) FROM storage_object_refs WHERE storage_key={literal(key)} AND owner_type='workflow'),
      'events',(SELECT jsonb_agg(e.details ORDER BY e.created_at) FROM workflow_events e
            JOIN vr2_workflows w ON w.id=e.workflow_id WHERE w.task_id='{task}' AND e.kind='workflow.source_recovery_started'),
      'publications',(SELECT count(*) FROM publish_jobs WHERE task_id='{task}'))""")
    return normalize(json.loads(raw), case)


def compare(port_c, port_r, root, sha, size):
    cases = [
      ("no hash", dict(checksum=False)), ("paused", dict(flow_state="paused")),
      ("published history", dict(history=True)), ("no receipt identity", dict(receipt=False)),
      ("receipt hash differs", dict(mismatch=True)), ("receipt size differs", dict(size_mismatch=True)),
      ("published task", dict(task_state="published")), ("legacy lease", dict(legacy=True)),
      ("unknown rights", dict(license_name="unknown")), ("gc object", dict(object_state="deleting")),
      ("gc workdir", dict(deleting_workdir=True)), ("empty file", dict(empty=True)),
      ("legacy storage key", dict(invalid_key=True)),
    ]
    for label, opts in cases:
        records = []
        for port in (port_r, port_c):
            case = seed(root, sha, size, label, **opts)
            old = snapshot(case)
            answers = [post(port, case, route) for route in ("youtube_download","youtube_download_enqueue")]
            assert all(r[0] == 409 for r in answers), (label, answers)
            now = snapshot(case)
            assert now == old, (label, old, now)
            records.append(normalize(answers, case))
        assert records[0] == records[1], (label, records)
    print("PASS blocked recovery differential", len(cases), flush=True)

    admitted = []
    for action in ("youtube_download", "youtube_download_enqueue"):
        records = []
        for port in (port_r, port_c):
            case = seed(root, sha, size, action, object_state="live")
            response = post(port, case, action)
            assert response[0] == (409 if action == "youtube_download" else 200), response
            if action == "youtube_download":
                assert response[1]["detail"]["code"] == "YOUTUBE_DOWNLOAD_IN_PROGRESS", response
            else:
                assert response[1] == {"task_id":case["task"],"status":"queued"}, response
            assert post(port, case, "youtube_download_enqueue") == (200, {"task_id":case["task"],"status":"queued"})
            snap = snapshot(case)
            assert len(snap["flows"]) == 2 and len(snap["jobs"]) == 2 and snap["pins"] == 1, snap
            assert snap["flows"][1]["configuration"] == {
                "source_recovery":{"asset_id":"fixture-asset","storage_key":"v2/raw/fixture-task/native/source.mp4",
                                   "sha256":sha,"size_bytes":size,"video_id":"0123456789A"},
                "auto_publish":False,"auto_publish_platforms":[],"auto_dub_p2":False}, snap
            assert snap["jobs"][1]["max_attempts"] == 4 and snap["publications"] == 0
            records.append((normalize(response,case),snap))
            if port == port_c: admitted.append(case)
        assert records[0] == records[1], (action, records)
    for port in (port_r, port_c):
        case = seed(root,sha,size,"concurrent")
        with ThreadPoolExecutor(max_workers=6) as pool:
            answers = list(pool.map(lambda i:post(port,case,"youtube_download" if i%2 else "youtube_download_enqueue"),range(6)))
        assert all((status == 200 and body["status"] == "queued") or
                   (status == 409 and body["detail"]["code"] == "YOUTUBE_DOWNLOAD_IN_PROGRESS")
                   for status,body in answers), answers
        snap=snapshot(case)
        assert len(snap["flows"]) == 2 and len(snap["jobs"]) == 2 and snap["publications"] == 0
    # Cross-runtime callers share the same task lock and generation fence.
    cross = seed(root,sha,size,"cross-runtime concurrent",object_state="live")
    with ThreadPoolExecutor(max_workers=8) as pool:
        answers = list(pool.map(lambda i:post(port_c if i%2 else port_r,cross,
            "youtube_download" if i%3 else "youtube_download_enqueue"),range(12)))
    assert all((status == 200 and body["status"] == "queued") or
               (status == 409 and body["detail"]["code"] == "YOUTUBE_DOWNLOAD_IN_PROGRESS")
               for status,body in answers), answers
    snap=snapshot(cross)
    assert len(snap["flows"]) == 2 and len(snap["jobs"]) == 2 and snap["pins"] == 1, snap
    print("PASS recovery admission DTO, proof, pin, cross-runtime concurrency and history differential", flush=True)
    return admitted


def worker_test(root, db, cases, good_fixture, wrong_fixture, sha):
    for case, sample in zip(cases, (good_fixture,wrong_fixture)):
        flow = sql(f"SELECT id FROM vr2_workflows WHERE task_id='{case['task']}' ORDER BY generation DESC LIMIT 1")
        path = root / f"v2/raw/{case['task']}/recovery-{flow}/source.mp4"
        path.parent.mkdir(parents=True,exist_ok=True)
        shutil.copyfile(sample,path)
    # Other cases in this disposable test database stay pending but unavailable.
    a,b=cases
    sql(f"UPDATE operation_inbox SET available_at=now()+interval '1 day' WHERE runtime_engine='rust-v2'"
        f" AND status='pending' AND task_id NOT IN ('{a['task']}','{b['task']}')")
    log = (root/"worker.log").open("wb")
    proc = subprocess.Popen([str(RUST),"worker"],env=env_for(root,db),stdout=log,stderr=log)
    try:
        for _ in range(160):
            good=sql(f"SELECT status FROM operation_inbox WHERE task_id='{a['task']}' AND generation=2")
            bad=sql(f"SELECT COALESCE(last_error,'') FROM operation_inbox WHERE task_id='{b['task']}' AND generation=2")
            if good=="succeeded" and bad:
                break
            if proc.poll() is not None:
                raise RuntimeError((root/"worker.log").read_text()[-4000:])
            time.sleep(.25)
        else:
            raise AssertionError((good,bad,(root/"worker.log").read_text()[-4000:]))
    finally:
        stop((proc,log,None))
    assert hashlib.sha256((root/a["key"]).read_bytes()).hexdigest()==sha
    assert "differs from historical asset" in bad and not (root/b["key"]).exists(),bad
    for case in cases:
        snap=snapshot(case)
        assert snap["jobs"][0]["state"]=="succeeded" and len(snap["assets"])==1
        assert snap["publications"]==0 and len(snap["flows"])==2
    assert snapshot(a)["flows"][1]["state"]=="succeeded" and snapshot(a)["task_status"]=="downloaded"
    print("PASS Rust Worker consumes C proof: exact-byte restoration and mismatched-byte rejection",flush=True)


def c_checkpoint_test(root, db, port, sample, wrong, sha, rust_case):
    size = sample.stat().st_size
    def make(label, staged=True):
        case=seed(root,sha,size,label,object_state="live")
        assert post(port,case,"youtube_download_enqueue")[0]==200
        flow=sql(f"SELECT id FROM vr2_workflows WHERE task_id='{case['task']}' ORDER BY generation DESC LIMIT 1")
        stage=root/f"v2/raw/{case['task']}/recovery-{flow}/source.mp4"
        if staged:
            stage.parent.mkdir(parents=True,exist_ok=True)
            shutil.copyfile(sample,stage)
        return case,flow,stage
    def run(case,flow):
        return subprocess.run([str(C),"download-recovery-checkpoint",case["task"],flow],
                              env=env_for(root,db),capture_output=True,text=True,timeout=20)
    good,flow,stage=make("C staged recovery")
    result=run(good,flow)
    assert result.returncode==0 and "settled: yes" in result.stdout,(result.stdout,result.stderr)
    assert (root/good["key"]).read_bytes()==sample.read_bytes()
    assert snapshot(good)==snapshot(rust_case),(snapshot(good),snapshot(rust_case))
    for case in (good,rust_case):
        assert sql(f"SELECT download_stage_bytes||':'||download_stage_total_bytes||':'||download_stage_percent FROM tasks WHERE id='{case['task']}'")==f"{size}:{size}:99"
        assert sql(f"SELECT duration_ms FROM assets WHERE id='{case['asset']}'")=="1000"
    assert "no" in run(good,flow).stdout
    assert post(port,good,"youtube_download_enqueue")== (200,{"task_id":good["task"],"status":"completed"})
    assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' AND kind='workflow.source_recovered'")== "1"
    print("PASS C checkpoint exact-byte restoration, Rust receipt/state differential and repeat",flush=True)
    existing,flow,stage=make("already restored",False)
    path=root/existing["key"]
    path.parent.mkdir(parents=True,exist_ok=True)
    shutil.copyfile(sample,path)
    result=run(existing,flow)
    assert result.returncode==0 and "settled: yes" in result.stdout,(result.stdout,result.stderr)
    assert snapshot(existing)["jobs"][1]["result"]["source"]=="existing_asset"
    for label in ("missing","wrong checksum","multiple formats","changed proof","symlink"):
        case,flow,stage=make(label,label!="missing")
        if label=="wrong checksum": shutil.copyfile(wrong,stage)
        if label=="multiple formats": shutil.copyfile(sample,stage.with_suffix(".mov"))
        if label=="changed proof":
            sql(f"UPDATE assets SET sha256='{'f'*64}' WHERE id='{case['asset']}'")
        if label=="symlink":
            stage.unlink()
            stage.symlink_to(sample)
        old=snapshot(case)
        result=run(case,flow)
        assert (result.returncode==0 and "settled: no" in result.stdout) if label in ("missing","changed proof") else result.returncode!=0,(label,result.stdout,result.stderr)
        assert not (root/case["key"]).exists() and snapshot(case)==old,label
    case,flow,stage=make("pause")
    sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
    result=run(case,flow)
    assert result.returncode==0 and "settled: no" in result.stdout and not (root/case["key"]).exists()
    sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    case,flow,stage=make("active Rust worker")
    sql(f"UPDATE vr2_jobs SET state='running',lease_token=gen_random_uuid(),lease_until=now()+interval '1 minute' WHERE workflow_id='{flow}'")
    result=run(case,flow)
    assert result.returncode==0 and "settled: no" in result.stdout and not (root/case["key"]).exists()
    sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE workflow_id='{flow}'")
    result=run(case,flow)
    assert result.returncode==0 and "settled: yes" in result.stdout,(result.stdout,result.stderr)
    assert snapshot(case)["task_status"]=="downloaded"
    case,flow,stage=make("competing C workers")
    with ThreadPoolExecutor(max_workers=4) as pool:
        results=list(pool.map(lambda _:run(case,flow),range(4)))
    assert sum("settled: yes" in r.stdout for r in results)==1,[(r.stdout,r.stderr) for r in results]
    assert snapshot(case)["task_status"]=="downloaded"
    assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' AND kind='workflow.source_recovered'")=="1"
    case,flow,stage=make("gc after admission")
    sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key={literal(case['key'])}")
    result=run(case,flow)
    assert result.returncode!=0 and not (root/case["key"]).exists(),(result.stdout,result.stderr)
    assert snapshot(case)["jobs"][0]["state"]=="succeeded"
    assert snapshot(case)["jobs"][1]["state"]=="running"
    print("PASS checkpoint reuse, missing/mismatch/ambiguity/proof/symlink/pause/lease and GC guards",flush=True)


try:
    db=initialize()
    with tempfile.TemporaryDirectory(prefix="videoroll-source-recovery-") as tmp:
        root=Path(tmp)
        instances=[]
        try:
            for binary in (RUST,C):
                instances.append(start(binary,root,db))
            fixtures=[root/"good.mp4",root/"wrong.mp4"]
            for file,color in zip(fixtures,("blue","red")):
                subprocess.run(["ffmpeg","-hide_banner","-nostdin","-loglevel","error","-f","lavfi","-i",
                    f"color=c={color}:s=160x90:r=10","-t","1","-c:v","libx264","-threads","1",
                    "-pix_fmt","yuv420p","-y",str(file)],check=True)
            sha=hashlib.sha256(fixtures[0].read_bytes()).hexdigest()
            admitted=compare(instances[1][2],instances[0][2],root,sha,fixtures[0].stat().st_size)
            worker_test(root,db,admitted,*fixtures,sha)
            c_checkpoint_test(root,db,instances[1][2],*fixtures,sha,admitted[0])
        finally:
            for instance in reversed(instances):
                stop(instance)
    print("PASS isolated C admission / Rust recovery differential")
finally:
    if created:
        subprocess.run(["docker","rm","-f","-v",CONTAINER],check=True,stdout=subprocess.DEVNULL)
