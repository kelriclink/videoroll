#!/usr/bin/env python3
"""Original native SAU intake router only: isolated PG/netns; NO worker."""
import argparse,hashlib,hmac,json,os,pathlib,signal,socket,subprocess,tempfile,time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js

A="11111111-1111-4111-8111-000000000073"
SECRET="synthetic-sau-intake-fixture-hmac-only"
TOKEN="v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
META={"title":"Fixed fixture direct SAU","desc":"Fixture description","tags":["fixture"]}
ROOT=f.ROOT
RUST=ROOT/"rust/.deps/sau-intake-target/release/examples/sau_intake_fixture"
DRIVER=f.C.parent/"vr_sau_direct_intake_driver"
TARGETS=[{"platform":"xiaohongshu","account_id":A,"key":"xiaohongshu:"+A}]

def request(port,t,batch=None,override=None,auth=TOKEN):
    path=f"http://127.0.0.1:{port}/sau/xiaohongshu/publish"
    payload={"platform":"xiaohongshu","task_id":t,"batch_id":batch,"account_id":A,
             "video":{"type":"storage","key":f"v2/render/{t}/fixture.mp4"},"cover":None,
             "meta":META,"platform_options":{},"force_retry":False}
    payload.update(override or {})
    headers={"Content-Type":"application/json"}
    if auth:headers["x-videoroll-internal-token"]=auth
    try:r=urlopen(Request(path,headers=headers,data=json.dumps(payload).encode(),method="POST"),timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)
def task(owner="rust",license="own",status="rendered",asset=True):
    t=str(uuid4());f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','{license}','{status}','{owner}')")
    if asset:f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','video_final','v2/render/{t}/fixture.mp4')")
    return t
def batch(t,mixed=False,correct=True):
    b=str(uuid4());f.sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json) VALUES('{b}','{t}','active',{js(TARGETS if correct else [{'platform':'douyin','account_id':A}])},{js({'runtime':'rust-mixed-v1'} if mixed else {})})");return b
def prior(t,b=None,status="submitting",started=False,operation=None):
    j=str(uuid4());bid=f.literal(b) if b else "NULL";op=f.literal(operation) if operation else "NULL"
    ext="'fixture-verified-id'" if status=="published" else "NULL"
    f.sql(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,state,meta_json,response_json,external_id,operation_key,started_at)
    VALUES('{j}','{t}',{bid},'xiaohongshu','{A}','{status}','{{"fixture":"historical"}}','{{"synthetic":true}}',{ext},{op},{"now()" if started else "NULL"})""")
    return j
def state(t):
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
       'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
       'batches',(SELECT COALESCE(jsonb_agg(to_jsonb(b) ORDER BY id),'[]') FROM publish_batches b WHERE task_id='{t}'),
       'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM publish_jobs j WHERE task_id='{t}'),
       'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY id),'[]') FROM outbox_events e WHERE aggregate_id IN(SELECT id::text FROM publish_jobs WHERE task_id='{t}')),
       'ops',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM operation_inbox o WHERE task_id='{t}' OR operation_key IN(SELECT operation_key FROM publish_jobs WHERE task_id='{t}')),
       'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM assets a WHERE task_id='{t}'))"""))
def launch(root,db,marker):
    with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    env={"HOME":str(root),"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,
         "VR_SAU_INTAKE_FIXTURE_MARKER":marker,"VR_SAU_INTAKE_FIXTURE_BIND":f"127.0.0.1:{port}",
         "VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK":"true","VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH":"true",
         "VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN":"false","VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX":"false",
         "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY":"true","VIDEOROLL_V2_STORAGE_ROOT":str(root)}
    trace=root/"rust.trace";log=(root/"rust.log").open("wb")
    p=subprocess.Popen(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(RUST)],env=env,stdout=log,stderr=log,start_new_session=True)
    for _ in range(100):
        if p.poll() is not None:break
        try:
            with urlopen(f"http://127.0.0.1:{port}/health",timeout=1) as r:
                if r.status==200:return p,log,port,trace,env
        except OSError:pass
        time.sleep(.1)
    stop((p,log,port,trace,env));raise RuntimeError("fixture Rust router not ready")
def stop(inst):
    p,log,_,_,_=inst
    try:os.killpg(p.pid,signal.SIGTERM)
    except ProcessLookupError:pass
    try:p.wait(timeout=8)
    except subprocess.TimeoutExpired:os.killpg(p.pid,signal.SIGKILL);p.wait()
    log.close()
def trace(path,root,binary):
    lines=path.read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    assert len(execs)==1 and str(binary) in execs[0],execs
    conns=[l for l in lines if "connect(" in l]
    assert conns and all(("AF_UNIX" in l and f'sun_path="{root}/pg/.s.PGSQL.5432"' in l) or ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l) for l in conns),conns

def driver(root,db,marker,t):
    env={"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),
         "VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
    path=root/"driver.trace"
    p=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(path),str(DRIVER),t],env=env,capture_output=True,text=True,check=True)
    trace(path,root,DRIVER);v=json.loads(p.stdout);
    if v["status"]==500:print(p.stderr,flush=True)
    return v["status"],v["body"]
def normalize(s,t):
    from datetime import datetime,timedelta
    for op in s["ops"]:
        assert datetime.fromisoformat(op["bili_sync_reference_deadline"])-datetime.fromisoformat(op["created_at"])==timedelta(days=7)
    ids={t:"TASK"}
    for table in ("jobs","events","ops","assets"):
        for i,row in enumerate(s[table]):ids[row["id"]]=table+str(i)
    def walk(v):
        if isinstance(v,str):
            for k,val in ids.items():v=v.replace(k,val)
            return v
        if isinstance(v,list):return [walk(x) for x in v]
        if isinstance(v,dict):
            return {k:("TIME" if isinstance(x,str) and (k.endswith("_at") or k.endswith("_until") or k=="bili_sync_reference_deadline") else walk(x)) for k,x in v.items()}
        return v
    return walk(s)
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.add_argument("--baseline",action="store_true");a=parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) VALUES('{A}','xiaohongshu','fixture-direct-xhs','',true,'valid')")
            rust=launch(root,db,marker);port=rust[2]
            t=task();x=request(port,t);print("original positive",x,flush=True);assert x[0]==200
            s=state(t);assert len(s["jobs"])==len(s["events"])==len(s["ops"])==1
            assert s["task"]["status"]=="publishing" and s["events"][0]["status"]=="native_pending" and s["ops"][0]["runtime_engine"]=="rust-sau-publish" and s["ops"][0]["status"]=="pending"
            assert request(port,t)==x and state(t)==s
            for label,status,started in (("repair","submitting",False),("started","submitting",True),("unknown","unknown",False),("published","published",True)):
                tt=task();j=prior(tt,status=status,started=started);before=state(tt);out=request(port,tt);print("original",label,out,flush=True);assert out[0]==200 and out[1]["job_id"]==j
                after=state(tt)
                if label=="repair":assert len(after["events"])==1 and len(after["ops"])==1
                else:assert after==before
            tt=task();old=batch(tt);new=batch(tt);j=prior(tt,old,"published",True)
            x=request(port,tt,new);print("original copy",x,flush=True);assert x[0]==200 and x[1]["job_id"]!=j
            assert len(state(tt)["events"])==0 and len(state(tt)["jobs"])==2
            if not a.baseline:
                rt=task();ct=task()
                rr=request(port,rt);cr=driver(root,db,marker,ct)
                assert rr[0]==cr[0]==200,(rr,cr)
                rnorm,cnorm=normalize(state(rt),rt),normalize(state(ct),ct)
                assert rnorm==cnorm,[(table,key,rn.get(key),cn.get(key)) for table in rnorm for rn,cn in zip(rnorm[table] if isinstance(rnorm[table],list) else [rnorm[table]],cnorm[table] if isinstance(cnorm[table],list) else [cnorm[table]]) for key in rn if rn.get(key)!=cn.get(key)]
                assert request(port,ct)==cr
                priorstate=state(ct);assert driver(root,db,marker,ct)==cr and state(ct)==priorstate
                for label,status,started in (("repair","submitting",False),("started","submitting",True),("unknown","unknown",False),("published","published",True)):
                    rt=task();ct=task();prior(rt,status=status,started=started);prior(ct,status=status,started=started)
                    rr=request(port,rt);cr=driver(root,db,marker,ct)
                    assert rr[0]==cr[0]==200 and normalize(state(rt),rt)==normalize(state(ct),ct),label
                    assert request(port,ct)==cr
                for opts in ({"owner":"python"},{"license":"unknown"},{"status":"canceled"},{"asset":False}):
                    rt=task(**opts);ct=task(**opts);before=state(ct)
                    rr=request(port,rt);cr=driver(root,db,marker,ct)
                    assert rr==cr and state(ct)==before,(opts,rr,cr)
                print("PASS fixed native direct no-batch Rust/C new admission, replay, repair, never requeue started/unknown/published, four refusal cases; full normalized DB rows")
            print("PASS original no-worker native direct intake lifecycle baseline",flush=True)
        finally:
            if rust:stop(rust);trace(rust[3],root,RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
