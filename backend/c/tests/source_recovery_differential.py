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
RUST = Path(os.environ.get("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-needed"))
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
    files = [ROOT / "backend/c/tests/bootstrap_legacy_for_integration.sql",
             *sorted((ROOT / "migrations/sql").glob("*.sql"))]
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


def start(binary, root, db, *, extra_env=None):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = dict(env_for(root, db), VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
    env.update(extra_env or {})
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


def worker_settlement_test(root,db,port,sample,wrong,sha):
    size=sample.stat().st_size
    def make(label,fixture=wrong,attempts=0):
        case=seed(root,sha,size,label,object_state="live")
        assert post(port,case,"youtube_download_enqueue")[0]==200
        flow=sql(f"SELECT id FROM vr2_workflows WHERE task_id='{case['task']}' AND generation=2")
        job=sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
        stage=root/f"v2/raw/{case['task']}/recovery-{flow}/source.mp4"
        stage.parent.mkdir(parents=True,exist_ok=True)
        if fixture is not None: shutil.copyfile(fixture,stage)
        sql(f"UPDATE vr2_jobs SET attempts={attempts} WHERE id='{job}'")
        return case,flow,job
    def tick(case,flow):
        return subprocess.run([str(C),"download-recovery-tick",case["task"],flow],
                              env=env_for(root,db),capture_output=True,text=True,timeout=25)
    def row(case,flow,job):
        raw=sql(f"""SELECT jsonb_build_object(
            'attempts',j.attempts,'state',j.state,'last_error',j.last_error,
            'released',j.lease_token IS NULL AND j.lease_until IS NULL,
            'retry_seconds',extract(epoch FROM j.available_at-j.updated_at)::int,
            'finished',j.finished_at IS NOT NULL,'workflow',w.state,'workflow_error',w.last_error,
            'task',t.status::text,'error_code',t.error_code,'task_error',t.error_message,
            'progress',jsonb_build_array(t.download_stage_bytes,t.download_stage_total_bytes,t.download_stage_percent),
            'events',(SELECT jsonb_agg(details ORDER BY created_at,id) FROM workflow_events
                       WHERE job_id=j.id AND kind='job.failed_attempt'))
            FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
            WHERE j.id='{job}'""")
        return json.loads(raw)
    def pause_signature(cases):
        raw=sql("SELECT value_json FROM app_settings WHERE key='workflow.global_pause'")
        data=json.loads(raw)
        data.pop("triggered_at",None)
        for s in data.get("samples",[]):
            s.pop("at",None)
            s["task"]=next(i for i,c in enumerate(cases) if c[0]["task"]==s["task"])
        return data
    def rust_once(case,flow,job):
        count=int(sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt'"))
        log=(root/"scoped-rust-worker.log").open("wb")
        proc=subprocess.Popen([str(RUST),"trial-worker","--task",case["task"],"--workflow",flow],
                               env=env_for(root,db),stdout=log,stderr=log)
        try:
            for _ in range(120):
                if int(sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt'"))>count:
                    break
                if proc.poll() is not None:
                    raise AssertionError((root/"scoped-rust-worker.log").read_text()[-3000:])
                time.sleep(.1)
            else:
                raise AssertionError((root/"scoped-rust-worker.log").read_text()[-3000:])
        finally:
            stop((proc,log,None))
    # Clear isolated fixture leases and old failure samples, never production.
    sql("UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE state='running';"
        "DELETE FROM app_settings WHERE key='workflow.global_pause'")
    records=[]
    for backend in ("rust","c"):
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        cases=[make(backend+" failed attempt"),make(backend+" exhaust",attempts=3),
               make(backend+" repeated error",attempts=3)]
        results=[]
        for i,entry in enumerate((cases[0],cases[0],cases[1],cases[2])):
            case,flow,job=entry
            if i==1: sql(f"UPDATE vr2_jobs SET available_at=now() WHERE id='{job}'")
            if backend=="rust": rust_once(*entry)
            else:
                run=tick(case,flow)
                assert run.returncode==0 and "settled: no" in run.stdout,(run.stdout,run.stderr)
            state=row(*entry)
            assert state["released"] and not (root/case["key"]).exists(),state
            assert len(snapshot(case)["assets"])==1 and snapshot(case)["jobs"][0]["state"]=="succeeded"
            assert snapshot(case)["publications"]==0
            results.append((state,pause_signature(cases)))
        assert [s[0]["attempts"] for s in results]==[1,2,4,3],results
        assert [s[0]["retry_seconds"] for s in results]==[30,60,240,0],results
        assert [s[0]["state"] for s in results]==["pending","pending","failed","pending"],results
        assert results[2][0]["task"]=="failed" and results[2][0]["error_code"]=="V2_WORKFLOW_FAILED"
        assert results[3][1]=={"paused":True,"source":"repeated_error","stage":"download","count":3,"window_seconds":300},results
        records.append(results)
    assert records[0]==records[1],records
    print("PASS actual Rust/C recovery worker retry delays, exhaustion, deduplication, auto-pause and refunded attempt",flush=True)

    sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    case,flow,job=make("missing checkpoint",fixture=None)
    assert "settled: no" in tick(case,flow).stdout
    assert sql(f"SELECT attempts FROM vr2_jobs WHERE id='{job}'")=="0"
    case,flow,job=make("good tick",fixture=sample)
    assert "settled: yes" in tick(case,flow).stdout
    assert (root/case["key"]).read_bytes()==sample.read_bytes()
    helper=C.with_name("vr_download_progress_test")
    def direct(kind,case,flow,job,token,generation,reason):
        return subprocess.run([str(helper),kind,db,case["task"],flow,job,token,str(generation),reason],
                              env=env_for(root,db),capture_output=True,text=True,timeout=15)
    case,flow,job=make("suspend and defer")
    token=str(uuid4())
    def lease(token):
        sql(f"UPDATE operation_inbox SET status='running',lease_token='{token}',lease_owner='fixture',"
            f" lease_until=now()+interval '2 minutes',attempt_count=1,last_error='retained error' WHERE id='{job}'")
    lease(token)
    sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}')")
    assert direct("defer",case,flow,job,token,2,"-").returncode==0
    assert sql(f"SELECT state||':'||attempts||':'||last_error FROM vr2_jobs WHERE id='{job}'")=="pending:0:retained error"
    assert sql(f"SELECT lease_owner IS NULL FROM operation_inbox WHERE id='{job}'")=="t"
    assert direct("defer",case,flow,job,token,2,"-").returncode!=0
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.global_paused'")=="1"
    sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    token=str(uuid4());lease(token)
    assert direct("defer",case,flow,job,token,1,"disk space unavailable").returncode!=0
    assert direct("defer",case,flow,job,str(uuid4()),2,"disk space unavailable").returncode!=0
    assert direct("defer",case,flow,job,token,2,"unclassified error").returncode!=0
    assert direct("defer",case,flow,job,token,2,"disk space unavailable").returncode==0
    assert sql(f"SELECT state||':'||attempts||':'||last_error||':'||extract(epoch FROM available_at-updated_at)::int FROM vr2_jobs WHERE id='{job}'")=="pending:0:disk space unavailable:60"
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.infrastructure_deferred'")=="1"
    info=json.loads(sql("SELECT value_json FROM app_settings WHERE key='workflow.global_pause'"))
    assert len(info["samples"])==1 and info["samples"][0]["fingerprint"]==hashlib.sha256(b"disk space unavailable").hexdigest()
    print("PASS C live-token and generation fences, cooperative pause and typed infrastructure deferral",flush=True)

    # Exercise a real Worker pause after admission, not just a synthetic
    # settlement. Both Workers must interrupt the probe while it is still
    # blocked, even at candidate discovery or after stdout closes.
    for backend,scope in (("rust","root"),("c","tick"),("c","root"),("c","backend"),("c","closed")):
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        case,flow,job=make(backend+" "+scope+" in-flight pause",fixture=sample)
        if scope=="backend":
            candidate=root/f"v2/raw/{case['task']}/recovery-{flow}/source.mp4"
            dest=candidate.parent/"native"/candidate.name
            dest.parent.mkdir()
            candidate.rename(dest)
        ready=root/(backend+"-"+scope+"-probe-ready")
        release=root/(backend+"-"+scope+"-probe-release")
        probe=root/(backend+"-"+scope+"-probe.sh")
        probe.write_text("#!/bin/sh\n: > \"$PAUSE_READY\"\n"
                         "i=0; while [ ! -e \"$PAUSE_RELEASE\" ] && [ \"$i\" -lt 100 ]; do sleep .1; i=$((i+1)); done\n"
                         "exec ffprobe \"$@\"\n")
        if scope=="closed":
            probe.write_text(probe.read_text().replace(': > "$PAUSE_READY"', 'exec 1>&-; : > "$PAUSE_READY"'))
        probe.chmod(0o700)
        env=dict(env_for(root,db),VIDEOROLL_V2_FFPROBE=str(probe),PAUSE_READY=str(ready),PAUSE_RELEASE=str(release))
        args=[str(RUST),"trial-worker","--task",case["task"],"--workflow",flow] if backend=="rust" else [
            str(C),"download-recovery-tick" if scope in ("tick","closed") else "download-recovery-run",case["task"],flow]
        proc=subprocess.Popen(args,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        try:
            for _ in range(80):
                if ready.exists(): break
                assert proc.poll() is None,proc.communicate()
                time.sleep(.1)
            else: raise AssertionError("probe did not start")
            assert sql(f"SELECT state||':'||attempts FROM vr2_jobs WHERE id='{job}'")=="running:1"
            sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}')")
            for _ in range(100):
                if sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.global_paused'")=="1": break
                if proc.poll() is not None: raise AssertionError(proc.communicate())
                time.sleep(.1)
            else: raise AssertionError("Worker did not suspend")
            assert sql(f"SELECT state||':'||attempts||':'||(lease_token IS NULL)::text FROM vr2_jobs WHERE id='{job}'")=="pending:0:true"
            assert not (root/case["key"]).exists()
            assert sql(f"SELECT state FROM vr2_workflows WHERE id='{flow}'")=="running"
            assert json.loads(sql(f"SELECT details FROM workflow_events WHERE job_id='{job}' AND kind='job.global_paused'"))=={"stage":"download","reason":None}
        finally:
            release.touch()
            if proc.poll() is None: proc.terminate()
            try: proc.communicate(timeout=10)
            except subprocess.TimeoutExpired: proc.kill();proc.communicate()
    print("PASS real Rust/C in-flight cooperative pause refunds attempt without source mutation",flush=True)


def actual_transfer_test(root,db,port,sample,wrong,sha):
    size=sample.stat().st_size
    fake=root/"recovery-ytdlp.py"
    fake.write_text("#!/usr/bin/env python3\nimport os, pathlib, shutil, sys, time\nargs=sys.argv[1:]\nif \"--version\" in args:\n    print(\"2026.01.01\")\n    sys.exit(0)\n# Rust metadata-only fallback is deliberately offline; do not create sidecars.\nif \"-o\" not in args:\n    sys.exit(1)\nout=pathlib.Path(args[args.index(\"-o\")+1].replace(\"%(ext)s\",\"mp4\"))\nassert out.is_relative_to(pathlib.Path(os.environ[\"VIDEOROLL_V2_STORAGE_ROOT\"]))\nwith open(os.environ[\"FAKE_LOG\"],\"a\") as log:\n    log.write(out.parent.name+\"\\n\")\nmode=os.environ[\"FAKE_MODE\"]\nif mode==\"fallback\" and out.parent.name==\"native\":\n    print(\"ERROR: Requested format is not available\",file=sys.stderr)\n    sys.exit(1)\nif mode==\"failure\":\n    print(\"ERROR: unable to download\",file=sys.stderr)\n    sys.exit(1)\nif mode==\"hold\":\n    pathlib.Path(os.environ[\"FAKE_READY\"]).touch()\n    for _ in range(250):\n        if pathlib.Path(os.environ[\"FAKE_RELEASE\"]).exists():\n            break\n        time.sleep(.1)\n    else:\n        sys.exit(2)\nsource=pathlib.Path(os.environ[\"FAKE_MEDIA\"])\nsize=source.stat().st_size\nprint(f\"[download] vr2|{size}|{size}|NA|NA|NA|100%\",flush=True)\nshutil.copyfile(source,out)\nif mode==\"wrong-info\":\n    out.with_suffix(\".info.json\").write_text('{\"id\":\"abcdefghijk\",\"title\":\"wrong video\"}')\n")
    fake.chmod(0o700)
    sql("DELETE FROM app_settings WHERE key='workflow.global_pause';"
        "UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE state='running';"
        "INSERT INTO app_settings(key,value_json) VALUES('youtube.settings',"
        "'{\"cookies_enabled\":false,\"parallel_download_enabled\":false,\"compatibility_mode_enabled\":false}')"
        " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
    def make(label):
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        case=seed(root,sha,size,label,object_state="live")
        assert post(port,case,"youtube_download_enqueue")[0]==200
        flow=sql(f"SELECT id FROM vr2_workflows WHERE task_id='{case['task']}' AND generation=2")
        job=sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
        folder=root/f"v2/raw/{case['task']}/recovery-{flow}"
        folder.mkdir(parents=True)
        return case,flow,job,folder
    def settings(entry,mode,fixture):
        case=entry[0]
        return dict(env_for(root,db),VIDEOROLL_V2_YT_DLP=str(fake),
                    FAKE_MODE=mode, FAKE_MEDIA=str(fixture),
                    FAKE_LOG=str(root/(case["task"]+".calls")),
                    FAKE_READY=str(root/(case["task"]+".ready")),
                    FAKE_RELEASE=str(root/(case["task"]+".release")))
    def calls(env):
        path=Path(env["FAKE_LOG"])
        return path.read_text().splitlines() if path.exists() else []
    def c_run(entry,env):
        return subprocess.run([str(C),"download-recovery-run",entry[0]["task"],entry[1]],
                              env=env,capture_output=True,text=True,timeout=30)
    def rust_run(entry,env):
        case,flow,job,_=entry
        log=(root/"transfer-rust.log").open("wb")
        proc=subprocess.Popen([str(RUST),"trial-worker","--task",case["task"],"--workflow",flow],
                               env=env,stdout=log,stderr=log)
        try:
            for _ in range(150):
                state=sql(f"SELECT state||':'||COALESCE(last_error,'') FROM vr2_jobs WHERE id='{job}'")
                if state=="succeeded:" or state not in ("pending:","running:"):
                    break
                if proc.poll() is not None: raise AssertionError((root/"transfer-rust.log").read_text()[-3000:])
                time.sleep(.1)
            else: raise AssertionError((root/"transfer-rust.log").read_text()[-3000:])
        finally:
            stop((proc,log,None))
    def receipt(entry):
        case,flow,job,_=entry
        return json.loads(sql(f"""SELECT jsonb_build_object('state',j.state,'attempts',j.attempts,
          'error',j.last_error,'result',j.result,'delay',CASE WHEN j.state='pending' THEN extract(epoch FROM j.available_at-j.updated_at)::integer ELSE NULL END,
          'progress',jsonb_build_array(t.download_stage_bytes,t.download_stage_total_bytes,t.download_stage_percent),
          'flow',w.state,'task',t.status::text)
          FROM vr2_jobs j JOIN tasks t ON t.id=j.task_id JOIN vr2_workflows w ON w.id=j.workflow_id
          WHERE j.id='{job}'""").replace(case["key"],"fixture-source"))
    for label,mode,fixture in (("fallback exact","fallback",sample),("wrong bytes","fallback",wrong),
                               ("extractor failure","failure",sample),("wrong info","wrong-info",sample)):
        records=[]
        for backend in ("rust","c"):
            entry=make(backend+" "+label)
            env=settings(entry,mode,fixture)
            if backend=="rust": rust_run(entry,env)
            else:
                run=c_run(entry,env)
                assert run.returncode==0,(label,run.stdout,run.stderr)
            state=receipt(entry)
            expected=["native","native-tv-android-web"] if mode=="fallback" else ["native"]
            assert calls(env)==expected,(backend,label,calls(env))
            assert state["attempts"]==1,(backend,label,state)
            assert len(snapshot(entry[0])["assets"])==1
            assert snapshot(entry[0])["jobs"][0]["state"]=="succeeded"
            assert snapshot(entry[0])["publications"]==0
            if label=="fallback exact":
                assert state["state"]=="succeeded" and (root/entry[0]["key"]).read_bytes()==sample.read_bytes()
            else:
                assert state["state"]=="pending" and state["delay"]==30 and not (root/entry[0]["key"]).exists(),state
            records.append(state)
        assert records[0]==records[1],(label,records)
    print("PASS actual Rust/C yt-dlp process fallback, single lease, exact bytes, wrong bytes, classified failure and wrong info identity",flush=True)

    # Crash-resume uses the completed backend-specific checkpoint before
    # launching yt-dlp. Ambiguous outputs are not reconciled by guessing.
    for duplicate in (False,True):
        entry=make("ambiguous backend" if duplicate else "reused backend")
        env=settings(entry,"failure",sample)
        for backend in (("native","native-tv-android-web") if duplicate else ("native-tv-android-web",)):
            path=entry[3]/backend/"source.mp4"
            path.parent.mkdir()
            shutil.copyfile(sample,path)
        run=c_run(entry,env)
        assert run.returncode==0 and not calls(env),(run.stdout,run.stderr,calls(env))
        assert receipt(entry)["state"]==("pending" if duplicate else "succeeded")
        assert (root/entry[0]["key"]).exists()==(not duplicate)
    for label in ("gc fence","publication fence","active lease"):
        entry=make(label)
        case,flow,job,_=entry
        env=settings(entry,"failure",sample)
        if label=="gc fence":
            sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key={literal(case['key'])}")
        elif label=="publication fence":
            sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,external_id)"
                f" VALUES('{uuid4()}','{case['task']}','bilibili','published','BVfixture','BVfixture')")
        else:
            sql(f"UPDATE vr2_jobs SET state='running',lease_token=gen_random_uuid(),lease_until=now()+interval '2 minutes' WHERE id='{job}'")
        run=c_run(entry,env)
        assert run.returncode==0 and not calls(env) and not (root/case["key"]).exists(),(label,run.stdout,run.stderr)
        if label=="active lease": sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}'")
    entry=make("historic key within current generation")
    case,flow,job,folder=entry
    suspect=str((folder/"native/source.mp4").relative_to(root))
    # Even a self-consistent altered proof cannot authorize a downloader to
    # write directly into the historical restoration key.
    sql(f"UPDATE assets SET storage_key={literal(suspect)} WHERE id='{case['asset']}';"
        f"UPDATE vr2_workflows SET configuration=jsonb_set(configuration,'{{source_recovery,storage_key}}',to_jsonb({literal(suspect)}::text)) WHERE id='{flow}'")
    env=settings(entry,"failure",sample)
    run=c_run(entry,env)
    assert run.returncode!=0 and not calls(env) and not (root/suspect).exists(),(run.stdout,run.stderr)
    assert sql(f"SELECT attempts FROM vr2_jobs WHERE id='{job}'")=="0"
    print("PASS nested backend checkpoint reuse, ambiguity, publication/GC, live lease and historical-key collision block new transfers",flush=True)

    # Freeze a real child process, alter the fixture's lease or destination,
    # then permit it to finish. The historical raw key must never be overwritten.
    for change in ("pause","lease lost","historical reappeared","gc during transfer"):
        entry=make(change)
        case,flow,job,_=entry
        env=settings(entry,"hold",sample)
        proc=subprocess.Popen([str(C),"download-recovery-run",case["task"],flow],
                              env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        token=None
        try:
            for _ in range(100):
                if Path(env["FAKE_READY"]).exists(): break
                assert proc.poll() is None,proc.communicate()
                time.sleep(.1)
            else: raise AssertionError("fake download did not start")
            assert sql(f"SELECT state||':'||attempts FROM vr2_jobs WHERE id='{job}'")=="running:1"
            if change=="pause":
                sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}')")
            elif change=="lease lost":
                token=str(uuid4())
                sql(f"UPDATE vr2_jobs SET lease_token='{token}' WHERE id='{job}'")
            elif change=="historical reappeared":
                original=root/case["key"];original.parent.mkdir(parents=True)
                shutil.copyfile(wrong,original)
            elif change=="gc during transfer":
                sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key={literal(case['key'])}")
            if change!="pause": Path(env["FAKE_RELEASE"]).touch()
            stdout,stderr=proc.communicate(timeout=15)
            if change=="pause":
                assert proc.returncode==0 and receipt(entry)["attempts"]==0 and receipt(entry)["state"]=="pending",(stdout,stderr)
            elif change=="lease lost":
                assert proc.returncode!=0 and sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{job}'")==token,(stdout,stderr)
                sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}'")
            else:
                assert proc.returncode==0 and receipt(entry)["state"]=="pending",(stdout,stderr)
            if change=="historical reappeared":
                assert (root/case["key"]).read_bytes()==wrong.read_bytes()
            else:
                assert not (root/case["key"]).exists(),change
        finally:
            Path(env["FAKE_RELEASE"]).touch()
            if proc.poll() is None: proc.terminate()
            try: proc.communicate(timeout=5)
            except subprocess.TimeoutExpired: proc.kill();proc.communicate()
    print("PASS in-flight transfer pause, lease loss, no-overwrite historical race and GC fence",flush=True)


def main():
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
                worker_settlement_test(root,db,instances[1][2],*fixtures,sha)
                actual_transfer_test(root,db,instances[1][2],*fixtures,sha)
            finally:
                for instance in reversed(instances):
                    stop(instance)
        print("PASS isolated C admission / Rust recovery differential")
    finally:
        if created:
            subprocess.run(["docker","rm","-f","-v",CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
