#!/usr/bin/env python3
"""Actual canonical dubbing control including uncertainty-only publish ledger; no Worker."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import http.client
import json
import os
import shutil
import signal
import socket
import stat
import subprocess
import time
from pathlib import Path
import tempfile
from uuid import uuid4, UUID
from knowledge_canonical_get_differential import Fixture, namespace_check, PATH, command, request

class OwnedFixture(Fixture):
    def inspect(self):
        # A daemon failure is not evidence of absence: checked list first,
        # then verify the exact unique identity, label, isolated network and bind.
        raw=command(self.docker("ps","-a","--no-trunc","--filter","name="+self.name,
                               "--format","{{.ID}}|{{.Names}}"),self.env)
        if not raw:return None
        rows=[line.split("|") for line in raw.splitlines()]
        assert len(rows)==1 and len(rows[0])==2 and rows[0][1]==self.name
        owner=rows[0][0]
        assert len(owner)==64 and all(c in "0123456789abcdef" for c in owner)
        assert self.container is None or owner==self.container
        fmt='{{.Id}}|{{.Name}}|{{index .Config.Labels "vr.fixture"}}|{{.HostConfig.NetworkMode}}|{{json .HostConfig.PortBindings}}|{{json .Mounts}}'
        v=command(self.docker("inspect","--format",fmt,owner),self.env).split("|",5)
        assert len(v)==6 and v[:4]==[owner,"/"+self.name,self.label,"none"]
        assert json.loads(v[4]) in ({},None)
        mounts=[m for m in json.loads(v[5]) if m["Type"]=="bind"]
        assert len(mounts)==1 and mounts[0]["Destination"]=="/var/run/postgresql" and mounts[0]["RW"] is True
        assert mounts[0]["Source"]==str(self.sock)
        return owner

def start_api(binary,label,f,instances,extra_env=None):
    root=f.root/label;root.mkdir()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    argv=[str(binary),"api"];trace=root/"trace";log=(root/"server.log").open("wb")
    env={"PATH":PATH,"HOME":str(root),"DATABASE_URL":f.db,"VIDEOROLL_V2_STORAGE_ROOT":str(root),
         "VIDEOROLL_V2_INTERNAL_TOKEN":f.token,"INTERNAL_API_SECRET":f.secret,
         "VIDEOROLL_V2_BIND":f"127.0.0.1:{port}","VIDEOROLL_V2_YT_DLP":"/bin/false",
         "VIDEOROLL_V2_WORKERS":"1","VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI":"false",
         "VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH":"false","VIDEOROLL_V2_ENABLE_SAU_PUBLISH":"false",
         "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP":"false","VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES":"false",
         "NO_PROXY":"127.0.0.1,localhost","no_proxy":"127.0.0.1,localhost"}
    if extra_env is not None:env.update(extra_env)
    cmd=["strace","-ff","-qq","-s","1024","-e","trace=execve,execveat,connect","-o",str(trace),*argv]
    try:p=subprocess.Popen(cmd,env=env,stdout=log,stderr=log,start_new_session=True)
    except BaseException:log.close();raise
    # Register exactly once before readiness, so even a startup failure receives
    # the same single owned teardown attempt and no untracked retry signal.
    inst=(p,log,port,trace,argv,cmd);instances.append(inst)
    for _ in range(120):
        if p.poll() is not None:break
        try:
            if request(port,"/health")[0]==200:return
        except (OSError,http.client.HTTPException):pass
        time.sleep(.1)
    raise RuntimeError("isolated application startup failed: "+label)

def stop_api(inst,f):
    p,log,_,trace,argv,cmd=inst
    def group_signal(sig):
        if p.poll() is not None:return
        assert os.getpgid(p.pid)==p.pid and os.readlink(f"/proc/{p.pid}/ns/net")==os.readlink("/proc/self/ns/net")
        with open(f"/proc/{p.pid}/cmdline","rb") as file:raw=file.read()
        assert raw.split(b"\0")[:-1]==[os.fsencode(x) for x in cmd],"owned strace identity changed"
        if p.poll() is None:os.killpg(p.pid,sig)
    try:
        group_signal(signal.SIGTERM)
        try:p.wait(timeout=8)
        except subprocess.TimeoutExpired:
            group_signal(signal.SIGKILL);p.wait(timeout=8)
        try:os.killpg(p.pid,0)
        except ProcessLookupError:pass
        else:raise RuntimeError("owned API process group cleanup uncertain")
    finally:log.close()
    lines=[line for t in trace.parent.glob(trace.name+".*") for line in t.read_text(errors="strict").splitlines()]
    execs=[x for x in lines if "execve(" in x or "execveat(" in x]
    expected=f"execve({json.dumps(argv[0])}, {json.dumps(argv)},"
    assert len(execs)==1 and expected in execs[0] and execs[0].endswith("= 0"),"unexpected exec identity"
    pg=0
    for x in (line for line in lines if "connect(" in line):
        if "AF_UNIX" in x and f'sun_path="{f.sock}/.s.PGSQL.5432"' in x:pg+=1
        elif "AF_UNIX" in x and 'sun_path="/var/run/nscd/socket"' in x and "= -1 ENOENT" in x:pass
        else:raise AssertionError("unexpected traced connect destination")
    assert pg>0,"no private PG trace"


def lit(v):return "'"+str(v).replace("'","''")+"'"
def js(v):return lit(json.dumps(v,ensure_ascii=False))+"::jsonb"
def uid():return str(uuid4())
def call(port,t,j,token,action="cancel",query=None,auth=True):
    c=http.client.HTTPConnection("127.0.0.1",port,timeout=30)
    try:
        q="?action="+action if query is None else query
        c.request("POST",f"/api/v1/tasks/{t}/dubbing_jobs/{j}/control"+q,body=b"ignored",
                  headers={"x-videoroll-v2-internal-token":token} if auth else {})
        r=c.getresponse();mime=r.getheader("Content-Type");raw=r.read(65537);assert len(raw)<=65536
        return r.status,mime,json.loads(raw) if mime and mime.startswith("application/json") else raw.decode()
    finally:c.close()

def full(f,t):
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(q) FROM tasks q WHERE id='{t}'),
      'flows',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY generation,id),'[]') FROM pipeline_runs w WHERE task_id='{t}'),
      'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY generation,stage,created_at,id),'[]') FROM operation_inbox j WHERE task_id='{t}' OR operation_key IN(SELECT 'publish-job:'||id::text FROM publish_jobs WHERE task_id='{t}')),
      'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY e.kind,e.created_at,e.id),'[]') FROM workflow_events e JOIN pipeline_runs w ON e.workflow_id=w.id WHERE w.task_id='{t}'),
      'mirror',(SELECT COALESCE(jsonb_agg(to_jsonb(s) ORDER BY created_at,id),'[]') FROM subtitle_jobs s WHERE task_id='{t}'),
      'executions',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY created_at,id),'[]') FROM render_executions e WHERE task_id='{t}'),
      'receipts',(SELECT COALESCE(jsonb_agg(to_jsonb(p) ORDER BY created_at,id),'[]') FROM publish_jobs p WHERE task_id='{t}'),
      'batches',(SELECT COALESCE(jsonb_agg(to_jsonb(b) ORDER BY created_at,id),'[]') FROM publish_batches b WHERE task_id='{t}'),
      'outbox',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY operation_key,id),'[]') FROM outbox_events o WHERE aggregate_type='publish_batch' AND aggregate_id IN(SELECT id::text FROM publish_batches WHERE task_id='{t}')),
      'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM assets a WHERE task_id='{t}'),
      'refs',(SELECT COALESCE(jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id,role),'[]') FROM storage_object_refs r WHERE owner_id IN(SELECT id FROM pipeline_runs WHERE task_id='{t}')),
      'workdirs',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY path_key),'[]') FROM storage_workdirs w WHERE task_id='{t}'))"""))

def normalize(t,s,aliases=()):
    ids={t:"TASK",**dict(aliases)}
    for name in ("flows","jobs","events","mirror","executions","receipts","batches","outbox","assets"):
        for i,row in enumerate(s[name]):ids.setdefault(row["id"],f"{name}:{i}")
    # Generated UUID/lease identities are not erased: their presence, row identity,
    # equality/wire references and exact unchanged raw snapshots remain checked.
    for i,row in enumerate(s["jobs"]):
        deadline=datetime.fromisoformat(row["bili_sync_reference_deadline"])
        created=datetime.fromisoformat(row["created_at"])
        assert deadline.tzinfo is not None and created.tzinfo is not None
        assert (deadline-created).total_seconds()==604800
        for key in ("lease_token","bili_sync_lease_token"):
            v=row.get(key)
            if v is not None:UUID(v);ids.setdefault(v,f"{key}:{i}")
    def project(v,k=""):
        if isinstance(v,dict):return {project(a):project(b,a) for a,b in v.items()}
        if isinstance(v,list):return [project(x,k) for x in v]
        if isinstance(v,str):
            if k.endswith("_at") or k.endswith("_until") or k in ("bili_sync_reference_deadline","retry_after"):
                # Some physical fields are text, but these suffixes are timestamp
                # columns or absent in the fixed synthetic records.
                if v in ("infinity","-infinity"):return v
                dt=datetime.fromisoformat(v);assert dt.tzinfo is not None
                if v.startswith(("2000-01-01","2099-01-01","2026-01-01","2026-01-02","2026-01-03","2026-01-04","2026-01-05")):return v
                delta=(dt-datetime.now(timezone.utc)).total_seconds()
                if k=="bili_sync_reference_deadline":
                    assert abs(delta-604800)<300;return "reference-plus-seven-days"
                if k=="available_at" and abs(delta-86400)<300:return "retention-plus-one-day"
                assert abs(delta)<300,("unexpected fixture timestamp",k)
                return "transaction-time"
            for a,b in ids.items():v=v.replace(a,b)
        return v
    return project(s)

def stamp(n):return f"2026-01-0{n}T00:00:00Z"
def target(platform="bilibili",account=None):return {"platform":platform,"account_id":account}
def batch_insert(f,t,expected,*,outcomes=None,request=None,state="active",created=2,finished=None):
    b=uid()
    f.sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets,outcomes_json,request_json,created_at,updated_at,finished_at) VALUES('{b}','{t}',{lit(state)},{js(expected)},{js(outcomes or {})},{js(request or {})},{lit(stamp(created))},{lit(stamp(created))},{'NULL' if finished is None else lit(stamp(finished))})")
    return b
def receipt(f,t,b,*,pid=None,platform="bilibili",state="submitting",response=None,inbox="owned",account=None):
    p=pid or uid();i=uid()
    f.sql(f"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,state,response_json,upload_active,lease_owner,lease_until,heartbeat_at,finished_at) VALUES('{p}','{t}',{lit(b) if b else 'NULL'},{lit(platform)},{lit(account) if account else 'NULL'},{lit(state)},{js(response) if response is not None else 'NULL'},true,'fixture-owner','2099-01-01',now(),'2026-01-02')")
    if inbox!="absent":
        status="processing" if inbox!="complete" else "completed"
        owner="rust-v2" if inbox!="other" else "python-owner"
        engine="python" if inbox!="native" else "rust-v2"
        result={"old":True} if inbox!="null" else None
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_owner,lease_until,result_json) VALUES('{i}','publish-job:{p}',{lit(engine)},{lit(status)},{lit(owner)},'2099-01-01',{js(result) if result is not None else 'NULL'})")
    return p
def configure(f,w,cfg):f.sql(f"UPDATE vr2_workflows SET configuration={js(cfg)} WHERE id='{w}'")
def make(f,old,mode,**opts):
    item=old.fixture(risky=True,task_state=opts.pop("task_state","publishing"),owner=opts.pop("owner","rust"))
    t,w,j=item;p=uid();b=None;aliases=[];foreign=None
    if mode=="none":return item,aliases,foreign,None
    if mode=="bad_uuid":configure(f,w,{"bilibili_direct_v1":{"publish_job_id":"not-uuid"}});return item,aliases,foreign,None
    if mode=="missing":
        configure(f,w,{"bilibili_auto_job_id":p});aliases.append((p,"MISSING_RECEIPT"));return item,aliases,foreign,None
    if mode=="cross":
        foreign=uid();f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{foreign}','local','authorized','publishing','rust')")
        receipt(f,foreign,None,pid=p);aliases.extend([(foreign,"FOREIGN_TASK"),(p,"FOREIGN_RECEIPT")])
        configure(f,w,{"bilibili_auto_job_id":p});return item,aliases,foreign,None
    if mode in ("batch","dup_event","stale","mixed_current","history65","parent","bad_parent","wrong_parent","bad_history"):
        expected=[target()];outcomes={};request={};kind=opts.get("kind","failed")
        if kind=="active":expected.append(target("douyin"))
        if kind=="partial":expected.append(target("douyin"));outcomes["douyin:default"]={"state":"published"}
        if kind=="success":expected=[target("douyin")];outcomes["douyin:default"]={"state":"published"}
        if kind=="bad_list":expected={}
        if kind=="empty":expected=[]
        if kind=="bad_platform":expected=[target("unknown")]
        if kind=="bad_key":expected=[{**target(),"key":"wrong"}]
        if kind=="duplicate":expected=[target(),target()]
        if kind=="too_many":expected=[target("bilibili",str(i)) for i in range(65)]
        if kind=="account":expected=[target("bilibili","测试"+("a"*600))]
        b=batch_insert(f,t,expected,outcomes=outcomes)
        if mode=="stale":batch_insert(f,t,expected,state="succeeded",created=3,finished=3)
        if mode=="mixed_current":batch_insert(f,t,[target("kuaishou")],state="succeeded",created=3,finished=3)
        if mode=="bad_history":batch_insert(f,t,{"bad":"history"},created=3)
        if mode=="history65":
            # Same key repeated by historical marker batches: no C-only 64-history cap.
            f.sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets,created_at,updated_at) SELECT gen_random_uuid(),'{t}','failed',{js([target()])},'2026-01-01','2026-01-01' FROM generate_series(1,65)")
        if mode in ("parent","wrong_parent","bad_parent"):
            flow,pjob=uid(),uid()
            f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES('{flow}','{t}',2,'running','publish','{{}}'); INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,state,operation_key,external_ticket) VALUES('{pjob}','{flow}','{t}','publish',2,'awaiting','parent:{pjob}',{lit('native-batch:'+b if mode!='wrong_parent' else 'wrong')})")
            request={"auto_parent":{"workflow_id":flow,"job_id":pjob,"generation":"bad" if mode=="bad_parent" else 2}}
            f.sql(f"UPDATE publish_batches SET request_json={js(request)} WHERE id='{b}'")
        if mode=="dup_event":
            f.sql(f"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) VALUES('{uid()}','legacy','publish_batch','{b}','legacy-event','{{}}','workflow-publish-finished:{b}:failed','pending')")
    receipt(f,t,b,pid=p,platform=opts.get("platform","bilibili"),state=opts.get("receipt_state","submitting"),response=opts.get("response"),inbox=opts.get("inbox","owned"))
    if opts.get("config")=="direct":configure(f,w,{"bilibili_direct_v1":{"publish_job_id":p},"bilibili_auto_job_id":"invalid-ignored"})
    else:configure(f,w,{"bilibili_auto_job_id":p})
    return item,aliases,foreign,b

def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):ap.add_argument("--"+lang,type=Path,required=True);ap.add_argument("--"+lang+"-sha256",required=True)
    a=ap.parse_args();bins=[a.rust.resolve(),a.c.resolve()]
    def hashes():
        for binary,digest in zip(bins,(a.rust_sha256,a.c_sha256)):
            with binary.open("rb") as file:assert hashlib.file_digest(file,"sha256").hexdigest()==digest
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b80-control-",dir="/tmp"))
    initial_root=root.lstat()
    assert stat.S_ISDIR(initial_root.st_mode) and initial_root.st_uid==os.geteuid()
    env={"PATH":PATH,"HOME":str(root)};namespace_check(env,a.parent_netns)
    f=OwnedFixture(root,env);instances=[]
    # Never remove trace/root if teardown or ownership verification is uncertain.
    try:
        f.init()
        for engine,b in zip(("rust","c"),bins):start_api(b,engine,f,instances)
        ports=[i[2] for i in instances]
        os.environ["VIDEOROLL_RUST_TEST_BINARY"]=str(bins[0]);os.environ["VIDEOROLL_C_TEST_BINARY"]=str(bins[1])
        import source_recovery_differential as rec
        import download_ordinary_claim_differential as claim
        import dubbing_job_control_differential as old
        rec.sql=claim.sql=old.sql=f.sql
        count=0
        def pair(label,make_case,action="cancel",status=200,detail=None,risky=False):
            nonlocal count
            vals=[]
            for engine,port in zip(("rust","c"),ports):
                item,aliases,foreign,b=make_case()
                t,w,j=item;before=full(f,t);other=full(f,foreign) if foreign else None
                compact=old.snapshot(item)
                ans=call(port,t,j,f.token,action)
                assert ans[0]==status,(label,engine,ans[0])
                if status==200:
                    assert ans[2]=={"job_id":j,"status":"paused" if action=="pause" else "canceled"}
                elif detail is not None:assert ans[2]=={"detail":detail},(label,engine,ans[2])
                after=full(f,t)
                if status!=200:assert before==after,(label,engine,"unexpected write")
                elif risky:
                    now=old.snapshot(item)
                    assert now["flow"][0]=="unknown"
                    assert now["jobs"]["publish"][0]=="unknown"
                    assert now["jobs"]["dubbing"]==compact["jobs"]["dubbing"]
                    assert now["jobs"]["subtitle"]==compact["jobs"]["subtitle"]
                    assert now["executions"]==compact["executions"] and now["mirror"]==compact["mirror"]
                    assert now["events"]==[["workflow.cancel_publish_unknown",{},False]]
                    assert after["executions"]==before["executions"] and after["mirror"]==before["mirror"]
                    for row in before["jobs"]:
                        if row["stage"] in ("dubbing","subtitle","render"):
                            assert next(x for x in after["jobs"] if x["id"]==row["id"])==row
                    if before["receipts"]:
                        prior=before["receipts"][0];updated=after["receipts"][0]
                        if prior["platform"]=="bilibili" and prior["state"]=="submitting":
                            assert updated["state"]=="unknown" and not updated["upload_active"]
                            assert updated["lease_owner"] is None and updated["lease_until"] is None
                            assert updated["response_json"]["recovery"]=="unknown" and updated["response_json"]["verify_platform_before_retry"] is True
                            if b is None:
                                expected="failed" if compact["task"][4]=="rust" and compact["task"][0]=="publishing" else compact["task"][0]
                                assert after["task"]["status"]==expected
                        else:assert updated==prior
                else:
                    old.check_transition(compact,old.snapshot(item),action,owner=compact["task"][4],
                                         job_state=compact["jobs"]["dubbing"][0],task_state=compact["task"][0],mirror=compact["mirror"][0])
                for k in ("assets","refs","workdirs"):assert before[k]==after[k],(label,k)
                if foreign:assert full(f,foreign)==other
                if status==200:
                    assert call(port,t,j,f.token,action)[0]==409
                    assert full(f,t)==after
                vals.append(((ans[0],ans[1],json.loads(json.dumps(ans[2]).replace(j,"DUB_JOB"))),normalize(t,after,aliases)))
            assert vals[0]==vals[1],(label,"wire or full ledger mismatch");count+=1
        def ordinary(**opts):return old.fixture(**opts),[],None,None
        for action in ("pause","cancel"):
            for opts in ({},{"job_state":"pending"},{"job_state":"running","mirror":"queued"},{"task_state":"published"},{"owner":"python"},{"remote":False}):
                pair("normal "+action+str(opts),lambda opts=opts:ordinary(**opts),action)
        for opts,status in (({"workflow_state":"paused"},409),({"workflow_state":"failed"},409),({"workflow_stage":"render"},409),({"job_state":"failed"},409),({"stage":"download","remote":False},404),({"batch":True},409)):
            for action in ("pause","cancel"):pair("refusal "+action+str(opts),lambda opts=opts:ordinary(**opts),action,status)
        pair("risky pause",lambda:ordinary(risky=True),"pause")
        for mode,opts,status in [
            ("none",{},200),("missing",{},200),("bad_uuid",{},500),("cross",{},200),
            ("receipt",{},200),("receipt",{"response":{"old":1,"previous_response":"prior"},"config":"direct"},200),
            ("receipt",{"response":["a"],"inbox":"null"},200),("receipt",{"response":False,"inbox":"absent"},200),
            ("receipt",{"inbox":"other"},200),("receipt",{"inbox":"complete"},200),("receipt",{"inbox":"native"},200),
            ("receipt",{"platform":"douyin"},200),("receipt",{"receipt_state":"submitted"},200),("receipt",{"owner":"python"},200),("receipt",{"task_state":"rendered"},200),
            *[("batch",{"kind":k},200) for k in ("failed","active","partial","success","account")],
            *[("batch",{"kind":k},409) for k in ("bad_list","empty","bad_platform","bad_key","duplicate","too_many")],
            ("stale",{},200),("mixed_current",{},200),("history65",{},200),("dup_event",{},200),
            ("parent",{},200),("parent",{"kind":"success"},200),("wrong_parent",{},200),("bad_parent",{},409),("bad_history",{},409)
        ]:
            pair(mode+str(opts),lambda mode=mode,opts=opts:make(f,old,mode,**opts),status=status,risky=True)
        item=old.fixture();before=full(f,item[0])
        for query in ("","?action=pause&action=cancel","?action=bad"):
            assert call(ports[0],item[0],item[2],f.token,query=query)==call(ports[1],item[0],item[2],f.token,query=query)
        for t,j in (("bad-id",item[2]),(item[0],"bad-id")):
            assert call(ports[0],t,j,f.token)==call(ports[1],t,j,f.token)
        assert call(ports[0],item[0],item[2],f.token,auth=False)==call(ports[1],item[0],item[2],f.token,auth=False)
        assert full(f,item[0])==before
        for risky in (False,True):
            item,_,_,_=make(f,old,"batch") if risky else ordinary()
            t,w,j=item;before=full(f,t)
            with ThreadPoolExecutor(max_workers=4) as pool:answers=list(pool.map(lambda port:call(port,t,j,f.token),ports*2))
            assert sorted(x[0] for x in answers)==[200,409,409,409]
            after=full(f,t);assert len(after["events"])==len(before["events"])+1
            if risky:assert len(after["outbox"])==1 and after["outbox"][0]["status"]=="native_pending"
        for table,event in (("workflow_events","workflow.cancel_publish_unknown"),("outbox_events","workflow.publish.finished")):
            col="kind" if table=="workflow_events" else "event_type"
            f.sql(f"CREATE FUNCTION b80_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.{col}={lit(event)} THEN RAISE EXCEPTION 'synthetic rollback'; END IF; RETURN NEW; END$$; CREATE TRIGGER b80_fail BEFORE INSERT ON {table} FOR EACH ROW EXECUTE FUNCTION b80_fail()")
            try:pair("rollback "+table,lambda:make(f,old,"batch"),status=500,risky=True)
            finally:f.sql(f"DROP TRIGGER b80_fail ON {table}; DROP FUNCTION b80_fail()")
        # Explicit malformed-DB timestamp holds: SQLx/Chrono's binary
        # infinity conversion may disconnect Rust; C returns conservative 500.
        # The pre-read case must not write; the postcommit WorkflowInfo case
        # must preserve the completed transaction despite the wire difference.
        for postcommit in (False,True):
            states=[]
            for engine,port in zip(("rust","c"),ports):
                item=old.fixture();t,w,j=item
                table,key=("pipeline_runs",w) if postcommit else ("tasks",t)
                f.sql(f"UPDATE {table} SET created_at='infinity' WHERE id='{key}'")
                before=full(f,t);compact=old.snapshot(item)
                if engine=="rust":
                    try:call(port,t,j,f.token)
                    except http.client.RemoteDisconnected:pass
                    else:raise AssertionError("malformed DB chronology Rust disconnect expected")
                    log=root/engine/"server.log"
                    with log.open("rb") as fd:
                        fd.seek(max(0,log.stat().st_size-65536));tail=fd.read(65536)
                    assert b"NaiveDateTime + TimeDelta" in tail and b"overflowed" in tail
                else:assert call(port,t,j,f.token)==(500,"application/json",{"detail":"internal server error"})
                after=full(f,t)
                if postcommit:old.check_transition(compact,old.snapshot(item),"cancel")
                else:assert before==after
                assert request(port,"/health")[0]==200
                states.append(normalize(t,after))
            assert states[0]==states[1],("malformed DB timestamp hold",postcommit)
        print("B80 two invalid-DB Chrono safety holds: pre-read unchanged and postcommit state retained; Rust disconnect/C500; healthy",flush=True)
        assert f.sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        assert f.sql("SELECT count(*) FROM assets")=="0"
        assert f.sql("SELECT count(*) FROM outbox_events WHERE status NOT IN ('pending','native_pending')")=="0"
        print(f"PASS B80 exact full HTTP/ledger {count} pairs, 2 mixed concurrency, 2 malformed-DB safety holds, auth/query/path and rollback; no Worker/dispatch",flush=True)
    finally:
        failures=[]
        for inst in reversed(instances):
            try:stop_api(inst,f)
            except BaseException as err:failures.append(err)
        try:
            f.close()
            assert f.inspect() is None
        except BaseException as err:failures.append(err)
        try:
            final_root=root.lstat()
            assert stat.S_ISDIR(final_root.st_mode) and (final_root.st_dev,final_root.st_ino,final_root.st_uid)==(initial_root.st_dev,initial_root.st_ino,initial_root.st_uid)
        except BaseException as err:failures.append(err)
        try:hashes()
        except BaseException as err:failures.append(err)
        if failures:
            print("PRIVATE_FIXTURE_CLEANUP_OR_TRACE_UNCERTAIN_ROOT_RETAINED",flush=True)
            raise failures[0]
        shutil.rmtree(root)
    print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
