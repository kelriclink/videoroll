#!/usr/bin/env python3
"""Historical P2 append admission differential. Only synthetic ledger intents; no media/worker."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from datetime import datetime, timezone
import hashlib
import http.client
import json
import os
from pathlib import Path
import shutil
import select
import socket
import stat
import subprocess
import tempfile
import time
from uuid import UUID, uuid4

if not __debug__:raise RuntimeError("B84 requires assertions enabled")

# All imported helpers are pinned to the independently checked source.  They
# are imported as libraries only; none of their old executable mains runs.
HELPERS={
 "dubbing_retry_completion_differential.py":"a0262d9f70c139ba475524fd437974532e983a1eef2a4a2f4efc78d9deebfc75",
 "subtitle_resume_action_differential.py":"106e65a070f12023d00fd8cd6cdbae5412068e9c6ea9cca5b7ec7318226901d2",
 "canonical_import_presets_wire.py":"36c90a0a80b989d1a8de9026b6ad2bf06a7bbc49f98bfcb989ecd35fa77605f6",
 "knowledge_canonical_get_differential.py":"66654b1d62d810446cdaef49667632b5297f5ae0e7febf21a124e7c181fc5c02",
 "source_recovery_differential.py":"e018a0952a30fe2ec5ce6aa881f7eb7fb3626b9c117bc34f35dbd0150720c62c",
 "bilibili_p2_admission_differential.py":"91e061f0243e6fb2782540693521dfa7c98bc6c0ffbf2f836f4f7688af49a597",
 "manual_publish_admission_differential.py":"3e832520fece4b4a8e2c5be12a41908f8fa6de4790cc949ebd78de7852044804",
 "manual_publish_guard_differential.py":"bebede62ff7784e50467c6fa72b8c5bd81257f20e53a2712cd44edfe8c597e49"}
def helper_hashes():
    for name,digest in HELPERS.items():
        with Path(__file__).with_name(name).open("rb") as file:assert hashlib.file_digest(file,"sha256").hexdigest()==digest,name
helper_hashes()
import dubbing_retry_completion_differential as retry
import subtitle_resume_action_differential as base
from knowledge_canonical_get_differential import namespace_check, PATH, wire

class OwnedFixture(retry.OwnedPG):
    # B83's checked final pg18 socket startup predicate, adapted locally to
    # avoid importing a different candidate worktree.  Intermediate owner/mode
    # combinations NEVER authorize any Docker exec or SQL.
    def __init__(self,root,env):
        super().__init__(root,env)
        self.startup=False;self.ready=False
    def init(self):
        self.startup=True
        try:
            super().init()
            self.ready=True
        finally:self.startup=False
    def inspect(self):
        final=(999,0,0o1775)
        if self.startup:
            assert self.container is not None
            deadline=time.monotonic()+5
            for attempt in range(10):
                assert retry.identity(self.root)==self.root_id
                assert retry.identity(self.sock)[:2]==self.sock_id[:2]
                owner=base.OwnedPG.inspect(self)
                assert owner==self.container
                mounts=json.loads(subprocess.run(self.docker("inspect","--format","{{json .Mounts}}",owner),
                    env=self.env,check=True,capture_output=True,text=True,timeout=5).stdout)
                binds=[m for m in mounts if m["Type"]=="bind"]
                assert len(binds)==1 and binds[0]["Source"]==str(self.sock)
                assert binds[0]["Destination"]=="/var/run/postgresql" and binds[0]["RW"] is True
                assert retry.identity(self.root)==self.root_id
                current=retry.identity(self.sock)
                assert current[:2]==self.sock_id[:2]
                if current[2:]==final:
                    assert super().inspect()==owner
                    assert retry.identity(self.sock)==current
                    return owner
                if attempt==9 or time.monotonic()>=deadline:break
                time.sleep(.1)
            raise AssertionError("owned PG socket startup final identity unavailable")
        owner=super().inspect()
        if self.ready and owner is not None:
            assert retry.identity(self.sock)==self.sock_id[:2]+final
        return owner

class OwnedApi(retry.OwnedApi):
    # Same B81 owned leader identity/stop/trace protocol; constructor locally
    # parameterized only for B84's explicit existing native gate and API role.
    def __init__(self,binary,root,f,enabled):
        self.root=root;self.root_id=retry.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        strace=shutil.which("strace",path=PATH);assert strace is not None
        self.strace_exe=str(Path(strace).resolve(strict=True))
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
        argv=[str(binary),"api"];trace=root/"trace"
        api_env={"PATH":PATH,"HOME":str(root),"DATABASE_URL":f.db,"VIDEOROLL_V2_STORAGE_ROOT":str(root),
             "VIDEOROLL_V2_INTERNAL_TOKEN":f.token,"INTERNAL_API_SECRET":f.secret,
             "VIDEOROLL_V2_BIND":f"127.0.0.1:{port}","VIDEOROLL_V2_YT_DLP":"/bin/false",
             "VIDEOROLL_V2_WORKERS":"1","VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI":"true",
             "VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH":"false","VIDEOROLL_V2_ENABLE_SAU_PUBLISH":"false",
             "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY":"true" if enabled else "false",
             "VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE":"true","VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL":"false",
             "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP":"false","VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES":"false",
             "NO_PROXY":"127.0.0.1,localhost","no_proxy":"127.0.0.1,localhost"}
        log=(root/"api.log").open("wb")
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect","-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        try:p=subprocess.Popen(self.cmd,env=api_env,stdout=log,stderr=log,start_new_session=True)
        except BaseException:log.close();raise
        self.instance=(p,log,port,trace,argv)
        try:self.leader=retry.proc_stat(p.pid)
        except (OSError,ValueError,IndexError):self.leader=None

def uid():return str(uuid4())
def lit(x):return "'"+str(x).replace("'","''")+"'"
def js(x):return lit(json.dumps(x,ensure_ascii=False))+"::jsonb"
def call(port,f,c,body=None,auth=True,method="POST",suffix="append_p2",*,raw=None,mime="application/json",path_task=None,path_pub=None):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=25)
    try:
        headers={}
        if mime is not None:headers["Content-Type"]=mime
        if auth:headers["x-videoroll-v2-internal-token"]=f.token
        if body is None:body={"dubbing_job_id":c["dub"]}
        t=c["task"] if path_task is None else path_task
        p=c["pub"] if path_pub is None else path_pub
        conn.request(method,f"/api/v1/tasks/{t}/publish_jobs/{p}/{suffix}",
                     body=(json.dumps(body).encode() if raw is None else raw) if method=="POST" else None,headers=headers)
        r=conn.getresponse();content_type=r.getheader("Content-Type");data=r.read(65537);assert len(data)<=65536 and r.getheader("Location") is None
        return r.status,content_type,json.loads(data) if content_type and content_type.startswith("application/json") else data.decode()
    finally:conn.close()

def seed(f,aid,mode="valid",title=None):
    c={x:uid() for x in ("task","pub","dub","render","recovery","asset","extra","extra_op")}
    c["aid"]=aid;c["cid"]=aid+10;c["sha"]="Aa"*32;c["size"]=42;c["mode"]=mode
    t,p,d,r,rec,a=[c[x] for x in ("task","pub","dub","render","recovery","asset")]
    key=f"v2/dubbing/{t}/historical-{r}-fixture.mp4";c["key"]=key
    bvid="BVfixture"
    aid_text=str(aid);aid_json=aid;cid_json=c["cid"];size_json=c["size"]
    if mode=="positive_strings":aid_text="+"+"000"+str(aid);aid_json=aid_text;cid_json="+"+"00"+str(c["cid"]);size_json="+00042"
    if mode=="aid_whitespace":aid_text=" "+str(aid)
    if mode=="aid_zero":aid_text="0"
    if mode=="aid_overflow":aid_text="9223372036854775808"
    if mode=="bvid_bad":bvid="not-bv"
    response={"mode":"web","result":{"aid":aid_json,"bvid":bvid},"video_parts":[{"upload":{"biz_id":cid_json}}]}
    if mode=="receipt_mismatch":response["result"]["aid"]=aid+1
    if mode=="reuse_null":response["reused_from_job_id"]=None
    if mode=="not_web":response["mode"]="client"
    if mode=="parts_two":response["video_parts"].append({"upload":{"biz_id":cid_json}})
    if mode=="cid_whitespace":response["video_parts"][0]["upload"]["biz_id"]=" "+str(cid_json)
    if mode=="cid_real":response["video_parts"][0]["upload"]["biz_id"]=float(c["cid"])
    if mode=="legacy_failed":response["auto_dub_p2"]={"state":"failed","upload":None,"cid":None,"upload_debug":None,"recovered":False}
    if mode=="legacy_upload":response["auto_dub_p2"]={"state":"failed","upload":{}}
    if mode=="legacy_recovered":response["auto_dub_p2"]={"state":"failed","recovered":True}
    if mode=="legacy_null":response["auto_dub_p2"]=None
    meta={"meta":{"title":" 【熟肉】历史标题 "},"title":"top"}
    if mode=="title_top":meta={"meta":{"title":""},"title":" 【熟肉】顶层 "}
    if mode=="title_default":meta={}
    if mode=="title_whitespace":meta={"meta":{"title":"  "},"title":"unused"}
    output={"render_job_id":r,"video_key":key,"youdub":{"stage":"done"}}
    if mode=="render_bad":output["render_job_id"]="bad"
    if mode=="key_bad":output["video_key"]="v2/dubbing/wrong"
    if mode=="stage_bad":output["youdub"]["stage"]="rendering_p2"
    result={"historical_dubbing_id":d,"video_key":key,"asset_id":a,"sha256":c["sha"],"size_bytes":size_json}
    if mode=="asset_bad":result["asset_id"]="bad"
    if mode=="sha_bad":result["sha256"]="x"*64
    if mode=="size_whitespace":result["size_bytes"]=" 42"
    req={"dubbing_id":d,"render_id":r}
    if mode=="recovery_mismatch":req["dubbing_id"]=c["extra"]
    owner="python" if mode=="owner" else "rust"
    taskstate="rendered" if mode=="task_status" else "published"
    pstate="submitted" if mode=="pub_state" else "published"
    platform="douyin" if mode=="platform" else "bilibili"
    account=lit(c["extra"]) if mode=="nondefault" else "NULL"
    # Accounts FK may be present in production schema; one wholly synthetic
    # default-empty row for only a denied foreign-account case.
    extra_sql=""
    if mode=="nondefault":extra_sql=f"INSERT INTO accounts(id,platform,name,secrets_encrypted) VALUES('{c['extra']}','bilibili','fixture:{c['extra']}','');"
    op=f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,result_json) VALUES('{rec}','rust-historical-p2-render:{r}','rust-historical-p2-render','{t}','completed',{js(req)},{js(result)});"
    if mode=="recovery_absent":op=""
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','authorized','{taskstate}','{owner}');
      {extra_sql}
      INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid,response_json,meta_json,account_id,lease_owner)
      VALUES('{p}','{t}','{platform}','{pstate}',{lit(aid_text)},{lit(bvid)},{js(response)},{js(meta)},{account},{lit("fixture") if mode=="p1_lease" else "NULL"});
      INSERT INTO dubbing_jobs(id,task_id,status,output_json,lease_owner) VALUES('{d}','{t}','{"failed" if mode=="dub_failed" else "succeeded"}',{js(output)},{lit("fixture") if mode=="dub_lease" else "NULL"});
      INSERT INTO render_jobs(id,task_id,status,lease_owner) VALUES('{r}','{t}','{"failed" if mode=="render_failed" else "succeeded"}',{lit("fixture") if mode=="render_lease" else "NULL"});
      {op}
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{a}','{t}','video_dubbed','{key}','{c["sha"]}',42);
      INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{c["sha"]}',{"43" if mode=="ledger_size" else "42"},'live',now()+interval '2 days');
      """)
    if mode not in ("ref_absent",):f.sql(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{t}','video_dubbed')")
    if mode=="ledger_deleting":
        # The original live-reference fence rejects acquisition on a deleting
        # object. Seed the legitimate reference while live, then change ONLY
        # this owned synthetic object's state to model stale/corrupt evidence.
        # Keep the fence enabled; the subsequent full raw snapshot must not
        # change on either rejected admission.
        f.sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key={lit(key)} AND state='live'")
        assert f.sql(f"""SELECT count(*) FROM storage_objects o JOIN storage_object_refs r ON r.storage_key=o.storage_key
          WHERE o.storage_key={lit(key)} AND o.state='deleting' AND r.owner_type='task'
          AND r.owner_id='{t}' AND r.role='video_dubbed'""")=="1"
    if mode=="unsettled_flow":f.sql(f"INSERT INTO pipeline_runs(id,task_id,workflow_name,state) VALUES('{c['extra']}','{t}','legacy','running')")
    if mode=="unsettled_pub":f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES('{c['extra']}','{t}','bilibili','draft')")
    if mode=="duplicate_aid":f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,aid) VALUES('{c['extra']}','{t}','bilibili','published','{aid}')")
    if mode in ("outbox_unsettled","outbox_settled"):
        f.sql(f"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status) VALUES('{c['extra']}','legacy','publish_job','{p}','bilibili_publisher.auto_dub_p2','fixture:{c['extra']}','{'dispatched' if mode=='outbox_settled' else 'pending'}')")
        if mode=="outbox_settled":f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,task_id) VALUES('{c['extra_op']}','fixture:{c['extra']}','completed','{t}')")
    if mode=="collision":f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status) VALUES('{p}','other:{p}','python','{t}','completed')")
    return c
def snapshot(f,c):
    t,p,key=c["task"],c["pub"],c["key"]
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(q) FROM tasks q WHERE id='{t}'),
      'pubs',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY created_at,id),'[]') FROM publish_jobs q WHERE task_id='{t}'),
      'dub',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY id),'[]') FROM dubbing_jobs q WHERE task_id='{t}'),
      'render',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY id),'[]') FROM render_jobs q WHERE task_id='{t}'),
      'flows',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY id),'[]') FROM pipeline_runs q WHERE task_id='{t}'),
      'ops',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY runtime_engine,operation_key,id),'[]') FROM operation_inbox q WHERE task_id='{t}' OR id='{p}'),
      'assets',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY id),'[]') FROM assets q WHERE task_id='{t}'),
      'objects',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY storage_key),'[]') FROM storage_objects q WHERE storage_key='{key}'),
      'refs',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY owner_type,owner_id,role),'[]') FROM storage_object_refs q WHERE storage_key='{key}' OR owner_id IN ('{t}','{p}')),
      'outbox',(SELECT coalesce(jsonb_agg(to_jsonb(q) ORDER BY id),'[]') FROM outbox_events q WHERE aggregate_id='{p}'),
      'append',(SELECT to_jsonb(x) FROM vr2_bilibili_p2_appends x WHERE publish_job_id='{p}'))"""))
def norm(c,s):
    ids={c[k]:k.upper() for k in ("task","pub","dub","render","recovery","asset","extra","extra_op")}
    aid,cid=c["aid"],c["cid"]
    # Distinct synthetic aids must remain distinct from their own corrupted
    # receipt identity; a JSON real CID must remain a real, not an integer.
    # Check exact source field and relation before any scoped normalization.
    if c["mode"]=="receipt_mismatch":
        value=s["pubs"][0]["response_json"]["result"]["aid"]
        assert type(value) is int and value==aid+1
    if c["mode"]=="cid_real":
        value=s["pubs"][0]["response_json"]["video_parts"][0]["upload"]["biz_id"]
        assert type(value) is float and value==float(cid)
    for row in s["ops"]:
        assert (datetime.fromisoformat(row["bili_sync_reference_deadline"])-datetime.fromisoformat(row["created_at"])).total_seconds()==604800
    def walk(v,k=""):
        if isinstance(v,dict):return {a:walk(b,a) for a,b in v.items()}
        if isinstance(v,list):return [walk(x,k) for x in v]
        if c["mode"]=="receipt_mismatch" and k=="aid" and type(v) is int and v==aid+1:
            return {"fixture_number_type":"integer","fixture_relative_identity":"AID+1"}
        if c["mode"]=="cid_real" and k=="biz_id" and type(v) is float and v==float(cid):
            return {"fixture_number_type":"real","fixture_relative_identity":"CID"}
        if type(v) is int and v in (aid,cid):return {"fixture_number_type":"integer","fixture_relative_identity":"AID" if v==aid else "CID"}
        if isinstance(v,str):
            if k.endswith("_at") or k.endswith("_until") or k in ("bili_sync_reference_deadline","retry_after"):
                if v in ("infinity","-infinity"):return v
                dt=datetime.fromisoformat(v);assert dt.tzinfo is not None
                delta=(dt-datetime.now(timezone.utc)).total_seconds()
                if k=="bili_sync_reference_deadline":assert abs(delta-604800)<300;return "seven-day"
                if k=="retain_until":assert abs(delta-172800)<300;return "two-day"
                assert abs(delta)<300,(k,"fixture timestamp")
                return "transaction-time"
            for a,b in ids.items():v=v.replace(a,b)
            for number,label,forms in ((aid,"AID",("", "+000"," ")),(cid,"CID",("", "+00"," "))):
                for prefix in forms:
                    if v==prefix+str(number):return prefix+label
        return v
    return walk(s)

def native_snapshot(f,c):
    # Full physical columns (not selected projections); all distinct scoped
    # storage identities, owner refs and sibling workflow/event/outbox records.
    t,p,key=c["task"],c["pub"],c["key"]
    full=snapshot(f,c)
    full.update(json.loads(f.sql(f"""SELECT jsonb_build_object(
       'events',(SELECT coalesce(jsonb_agg(to_jsonb(e) ORDER BY e.id),'[]') FROM workflow_events e JOIN pipeline_runs w ON e.workflow_id=w.id WHERE w.task_id='{t}'),
       'mirror',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY id),'[]') FROM subtitle_jobs x WHERE task_id='{t}'),
       'executions',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY id),'[]') FROM render_executions x WHERE task_id='{t}'),
       'batches',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY id),'[]') FROM publish_batches x WHERE task_id='{t}'),
       'objects',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY storage_key),'[]') FROM storage_objects x WHERE storage_key={lit(key)} OR storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
       'refs',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY storage_key,owner_type,owner_id,role),'[]') FROM storage_object_refs x
                 WHERE owner_id IN ('{t}','{p}') OR owner_id IN(SELECT id FROM pipeline_runs WHERE task_id='{t}')
                 OR owner_id IN(SELECT id FROM operation_inbox WHERE task_id='{t}')
                 OR storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
       'outbox',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY id),'[]') FROM outbox_events x
                 WHERE aggregate_id IN ('{p}','{t}') OR aggregate_id IN(SELECT id::text FROM publish_batches WHERE task_id='{t}')),
       'workdirs',(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY path_key),'[]') FROM storage_workdirs x WHERE task_id='{t}'))""")))
    return full

def native_norm(c,s,answer):
    ids={c["task"]:"TASK",c["pub"]:"PUB",c["dub"]:"DUB"}
    if "retry_dub" in c:ids[c["retry_dub"]]="DUB:retry"
    def bind(v,label):
        if v is not None:
            assert str(UUID(v))==v
            assert v not in ids or ids[v]==label,(label,"unexpected duplicate identity")
            assert label not in ids.values() or ids.get(v)==label,(label,"duplicate semantic identity")
            ids[v]=label
    for row in s["flows"]:bind(row["id"],"FLOW:"+str(row["generation"]))
    for row in s["assets"]:
        label="ASSET:"+row["kind"]
        if row["kind"]=="video_dubbed" and "retry_key" in c:
            assert row["storage_key"] in (c["key"],c["retry_key"])
            if row["storage_key"]==c["retry_key"]:label+=":retry"
        bind(row["id"],label)
    for row in s["ops"]:
        if row["id"] not in ids:bind(row["id"],"OP:"+str(row["runtime_engine"])+":"+str(row["stage"]))
        label=ids[row["id"]]
        for k in ("dubbing_model_job_id","lease_token","bili_sync_lease_token"):
            bind(row.get(k),label+":"+k)
        assert (datetime.fromisoformat(row["bili_sync_reference_deadline"])-datetime.fromisoformat(row["created_at"])).total_seconds()==604800
    for component in c["key"].split("/"):
        try:parsed=str(UUID(component))
        except ValueError:continue
        if parsed==component and component not in ids:bind(component,"KEY-OWNER")
    # These extra task-local tables are retained in full, and no unexpected
    # unexplained identity is erased.  Any new row fails equality or identity
    # validation rather than being dropped.
    def walk(v,k=""):
        if isinstance(v,dict):return {a:walk(b,a) for a,b in v.items()}
        if isinstance(v,list):return [walk(x,k) for x in v]
        if type(v) is int and v==c["aid"]:return {"fixture_number_type":"integer","fixture_relative_identity":"AID"}
        if isinstance(v,str):
            if k.endswith("_at") or k.endswith("_until") or k in ("bili_sync_reference_deadline","retry_after"):
                dt=datetime.fromisoformat(v);assert dt.tzinfo is not None
                delta=(dt-datetime.now(timezone.utc)).total_seconds()
                if k=="bili_sync_reference_deadline":assert abs(delta-604800)<300;return "seven-day"
                if k=="retain_until":
                    if v.startswith("2026-01-02"):return v
                    assert abs(delta-172800)<300;return "two-day"
                assert abs(delta)<300,(k,"fixture timestamp")
                return "transaction-time"
            for old,new in ids.items():v=v.replace(old,new)
            # AID normalization is only numeric identity text, not an arbitrary
            # substring replacement inside a checksum or other opaque value.
            if v==str(c["aid"]):return "AID"
        return v
    normalized=walk(s)
    for name,rows in normalized.items():
        if isinstance(rows,list):rows.sort(key=lambda x:json.dumps(x,sort_keys=True,ensure_ascii=False))
    return [[answer[0],answer[1],walk(answer[2])],normalized]

def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):ap.add_argument("--"+lang,type=Path,required=True);ap.add_argument("--"+lang+"-sha256",required=True)
    opt=ap.parse_args();bins=[opt.rust.resolve(),opt.c.resolve()]
    def hashes():
        for b,h in zip(bins,(opt.rust_sha256,opt.c_sha256)):
            with b.open("rb") as file:assert hashlib.file_digest(file,"sha256").hexdigest()==h
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b84-p2-",dir="/tmp"));initial=root.lstat()
    assert stat.S_ISDIR(initial.st_mode) and initial.st_uid==os.geteuid()
    env={"PATH":PATH,"HOME":str(root)};namespace_check(env,opt.parent_netns)
    f=OwnedFixture(root,env);instances=[];cleanup_errors=[];aid=810000;count=0
    launch_uncertain=False
    def start(binary,label,enabled=True):
        nonlocal launch_uncertain
        work=root/label;work.mkdir()
        try:api=OwnedApi(binary,work,f,enabled)
        except BaseException:launch_uncertain=True;raise
        instances.append(api) # before any health probe, so teardown owns it
        api.wait_ready()
        return api.instance[2]
    def stop_all():
        failures=[]
        for api in reversed(instances):
            if not api.attempted:
                try:api.stop()
                except BaseException as err:failures.append(err)
            try:assert api.absent and retry.group_absent(api.instance[0].pid),"owned group absence unproved"
            except BaseException as err:failures.append(err)
        # Independent trace proof even after stop error; never retry signals.
        for api in instances:
            try:
                api.trace(f)
                for path in api.instance[3].parent.glob("trace.*"):
                    assert path.name.rsplit(".",1)[1].isdigit()
                    assert retry.proc_stat(int(path.name.rsplit(".",1)[1])) is None,"trace PID absence unproved"
            except BaseException as err:failures.append(err)
        instances.clear()
        cleanup_errors.extend(failures)
        if failures:raise failures[0]
    def make(mode="valid"):
        nonlocal aid
        aid+=100;return seed(f,aid,mode)
    reference_ledger=None
    try:
        f.init();ports=[start(b,engine) for b,engine in zip(bins,("rust","c"))]
        def pair(mode,status=200,bodyfn=None,detail=None):
            nonlocal count,reference_ledger
            values=[]
            for engine,port in zip(("rust","c"),ports):
                c=make(mode);before=snapshot(f,c)
                body=bodyfn(c) if bodyfn else None
                ans=call(port,f,c,body)
                assert ans[0]==status,(mode,engine,ans[0],status)
                if detail is not None:assert ans[2]=={"detail":detail},(mode,engine,ans[2])
                after=snapshot(f,c)
                if status==200:
                    assert ans[2]=={"publish_job_id":c["pub"],"dubbing_job_id":c["dub"],"aid":c["aid"],"state":"queued","attempt":1}
                    op=next(x for x in after["ops"] if x["id"]==c["pub"])
                    assert op["runtime_engine"]=="rust-historical-p2-append" and op["p2_dubbing_job_id"]==c["recovery"] and op["p2_state"]=="queued"
                    assert len(after["refs"])==len(before["refs"])+1
                    for key in ("task","pubs","dub","render","flows","assets","objects","outbox"):assert after[key]==before[key]
                    assert call(port,f,c,body)==ans and snapshot(f,c)==after
                    public=call(port,f,c,method="GET",suffix="p2")
                    assert public[0]==200 and public[2]["dubbing_job_id"]==c["dub"]
                    assert snapshot(f,c)==after
                else:assert before==after,(mode,engine,"unexpected write")
                wire_response=list(ans[:2])+[json.loads(json.dumps(ans[2]).replace(c["pub"],"PUB").replace(c["dub"],"DUB").replace(str(c["aid"]),"810000"))]
                values.append([wire_response,norm(c,after)])
            assert wire(values[0],values[1]),(mode,"full wire/ledger mismatch");count+=1
            if mode=="valid" and status==200 and bodyfn is None and reference_ledger is None:
                reference_ledger=values[0][1]
        for mode in ("valid","positive_strings","legacy_failed","title_top","title_default","title_whitespace","outbox_settled"):
            pair(mode)
        for title in ("自定义 标题","\u2003  ","a"*80):
            pair("valid",bodyfn=lambda c,title=title:{"dubbing_job_id":c["dub"],"title":title})
        for title in ("x"*81,"x\u0001y"):
            pair("valid",400,bodyfn=lambda c,title=title:{"dubbing_job_id":c["dub"],"title":title})
        for mode,detail in [
          ("owner","historical append requires Rust-owned published task"),("task_status","historical append requires Rust-owned published task"),
          ("pub_state","historical P1 requires confirmed default-account Bilibili archive without lease"),("platform","historical P1 requires confirmed default-account Bilibili archive without lease"),
          ("nondefault","historical P1 requires confirmed default-account Bilibili archive without lease"),("p1_lease","historical P1 requires confirmed default-account Bilibili archive without lease"),
          ("aid_whitespace","historical P1 aid missing"),("aid_zero","historical P1 aid missing"),("aid_overflow","historical P1 aid missing"),("bvid_bad","historical P1 bvid missing"),
          ("receipt_mismatch","historical P1 receipt identity mismatch"),("reuse_null","historical P1 receipt identity mismatch"),("not_web","historical P1 receipt identity mismatch"),
          ("parts_two","historical P1 must have exactly one recorded part"),("cid_whitespace","historical P1 CID missing"),("cid_real","historical P1 CID missing"),
          ("legacy_upload","legacy P2 outcome requires manual reconciliation"),("legacy_recovered","legacy P2 outcome requires manual reconciliation"),("legacy_null","legacy P2 outcome requires manual reconciliation"),
          ("unsettled_flow","historical archive has unsettled delivery or duplicate identity"),("unsettled_pub","historical archive has unsettled delivery or duplicate identity"),
          ("duplicate_aid","historical archive has unsettled delivery or duplicate identity"),("outbox_unsettled","historical archive has unsettled delivery or duplicate identity"),
          ("dub_failed","historical dubbing not succeeded"),("dub_lease","historical dubbing not succeeded"),("render_bad","historical render identity missing"),("key_bad","historical recovered P2 key missing"),("stage_bad","historical dubbing stage incomplete"),
          ("recovery_absent","exact historical recovery proof missing"),("recovery_mismatch","exact historical recovery proof missing"),("render_failed","exact historical recovery proof missing"),("render_lease","exact historical recovery proof missing"),
          ("asset_bad","recovery asset missing"),("sha_bad","recovery checksum missing"),("size_whitespace","recovery size missing"),("ledger_size","historical P2 asset ledger mismatch"),("ledger_deleting","historical P2 asset ledger mismatch"),("ref_absent","historical P2 asset ledger mismatch"),("collision","historical P2 intent identity collision")]:
            # An unadopted Python task is blocked by read_task before evidence.
            if mode=="owner":pair(mode,404,detail="resource not found: V2 task not found")
            else:pair(mode,409,detail="conflict: "+detail)
        # Mixed replay and terminal-state refusal. Preserve nullable attempt
        # and recovery ID in DB while returning the original dubbing ID.
        for state in ("queued","uploading","uploaded","submitting","unknown","published","failed"):
            c=make();first=call(ports[0],f,c);assert first[0]==200
            f.sql(f"UPDATE operation_inbox SET p2_state='{state}',p2_attempt=NULL WHERE id='{c['pub']}'")
            before=snapshot(f,c)
            ans=[call(port,f,c) for port in ports]
            assert ans[0]==ans[1] and ans[0][0]==(200 if state in ("queued","uploading","uploaded","submitting") else 409)
            if ans[0][0]==200:assert ans[0][2]["attempt"] is None and ans[0][2]["dubbing_job_id"]==c["dub"]
            assert snapshot(f,c)==before
        for mutation in ("proof_string","proof_real","title","extra_key"):
            c=make();assert call(ports[0],f,c)[0]==200
            if mutation=="proof_string":change="request_json=jsonb_set(request_json,'{aid}',to_jsonb(p2_aid::text))"
            elif mutation=="proof_real":change="request_json=jsonb_set(request_json,'{aid}',to_jsonb(p2_aid::numeric+0.0))"
            elif mutation=="extra_key":change="request_json=request_json||'{\"extra\":true}'::jsonb"
            else:change="p2_title='different'"
            f.sql(f"UPDATE operation_inbox SET {change} WHERE id='{c['pub']}'")
            before=snapshot(f,c);answers=[call(port,f,c) for port in ports]
            assert answers[0]==answers[1] and answers[0][0]==409 and snapshot(f,c)==before
        def expected_reply(c):
            return (200,"application/json",{"publish_job_id":c["pub"],"dubbing_job_id":c["dub"],"aid":c["aid"],"state":"queued","attempt":1})
        busy=(503,"application/json",{"detail":"workdir scanner busy"})
        def exact_wire(a,b):return wire(list(a),list(b))
        def category(c,item):
            code,mime,body=item
            if code==200 and wire(body,expected_reply(c)[2]):return "queued-exact-body"
            if code==503 and body==busy[2]:return "shared-workdir-busy"
            if code==500 and body=={"detail":"internal server error"}:return "internal-error"
            if code==409 and body=={"detail":"conflict: historical P2 intent identity collision"}:return "intent-collision"
            if code==409 and body=={"detail":"conflict: another P2 intent owns the archive"}:return "archive-conflict"
            return "other-response"
        def verify_one_ledger(c,before,after):
            expected_proof={"publish_job_id":c["pub"],"historical_dubbing_id":c["dub"],"recovery_id":c["recovery"],"aid":c["aid"],
                            "p1_cid":c["cid"],"bvid":"BVfixture","video_key":c["key"],"sha256":c["sha"],"size_bytes":c["size"]}
            ops=[x for x in after["ops"] if x["id"]==c["pub"]]
            refs=[x for x in after["refs"] if x["owner_type"]=="native_bilibili_p2" and x["owner_id"]==c["pub"] and x["role"]=="p2_video" and x["storage_key"]==c["key"]]
            unchanged=all(after[k]==before[k] for k in ("task","pubs","dub","render","flows","assets","objects","outbox"))
            old_ops=[x for x in after["ops"] if x["id"]!=c["pub"]]
            old_refs=[x for x in after["refs"] if x not in refs]
            proof_match=len(ops)==1 and wire(ops[0]["request_json"],expected_proof) and ops[0]["runtime_engine"]=="rust-historical-p2-append" and ops[0]["p2_dubbing_job_id"]==c["recovery"] and ops[0]["p2_state"]=="queued" and ops[0]["p2_attempt"]==1
            appended=after["append"]
            append_match=isinstance(appended,dict) and appended["publish_job_id"]==c["pub"] and appended["dubbing_job_id"]==c["recovery"] and appended["task_id"]==c["task"] and appended["aid"]==c["aid"] and appended["state"]=="queued" and appended["attempt"]==1
            full=reference_ledger is not None and wire(norm(c,after),reference_ledger)
            print("B84 mixed ledger diagnostic",unchanged,old_ops==before["ops"],old_refs==before["refs"],len(ops),len(refs),proof_match,append_match,full,flush=True)
            assert unchanged and old_ops==before["ops"] and old_refs==before["refs"] and len(refs)==1 and proof_match and append_match and full
        def mixed(labels,allow_busy):
            c=make();before=snapshot(f,c)
            with ThreadPoolExecutor(max_workers=6) as pool:answers=list(pool.map(lambda name:call(ports[0 if name=="rust" else 1],f,c),labels))
            print("B84 mixed concurrency diagnostic",[(engine,x[0],category(c,x),x[1]=="application/json") for engine,x in zip(labels,answers)],flush=True)
            after=snapshot(f,c);verify_one_ledger(c,before,after)
            exact=expected_reply(c);refused=[]
            for engine,ans in zip(labels,answers):
                if not exact_wire(ans,exact):
                    assert allow_busy and engine=="c" and exact_wire(ans,busy),"unexpected mixed response category"
                    refused.append(engine)
            assert len(refused)<labels.count("c") and (allow_busy or not refused)
            for _ in refused:assert exact_wire(call(ports[1],f,c),exact) and snapshot(f,c)==after
            print("PASS B84 mixed",labels.count("rust"),"Rust",labels.count("c"),"C",len(answers)-len(refused),"exact success",len(refused),"explicit shared-cap refusal, each retried exact/no mutation",flush=True)
            return len(refused)
        # Retain original 3R+3C. Its exact C transport overload is not a
        # successful admission and is recorded separately, never counted equal.
        mixed_busy=mixed(("rust","c")*3,True)
        assert mixed(("rust","rust","c","rust","rust","c"),False)==0
        # Actual archive advisory contention on the exact owned DB.
        @contextmanager
        def archive_lock(c):
            assert f.inspect()==f.container
            # Bound both the private PostgreSQL statements/idle transaction and
            # the local marker read. No process signal is needed: own pipe EOF
            # and bounded reap, with exact fixture retained if uncertain.
            docker=shutil.which("docker",path=PATH);assert docker is not None
            exe=str(Path(docker).resolve(strict=True))
            argv=[exe,*f.docker("exec","-i","-e","PGOPTIONS=-c statement_timeout=5000 -c idle_in_transaction_session_timeout=10000",
                               f.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1")[1:]]
            lock=subprocess.Popen(argv,env=f.env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL)
            try:
                leader=retry.proc_stat(lock.pid)
                assert leader is not None and leader[0]!="Z"
                expected=bytes((0,)).join(os.fsencode(x) for x in argv)+bytes((0,))
                def exact():
                    current=retry.proc_stat(lock.pid)
                    if current is None or current[0]=="Z":return None
                    assert current[1:]==leader[1:] and lock.returncode is None
                    assert os.readlink(f"/proc/{lock.pid}/exe")==exe
                    for ns in ("net","mnt"):assert os.readlink(f"/proc/{lock.pid}/ns/{ns}")==os.readlink(f"/proc/self/ns/{ns}")
                    with open(f"/proc/{lock.pid}/cmdline","rb") as file:raw=file.read(len(expected)+1)
                    after=retry.proc_stat(lock.pid)
                    if after is None or after[0]=="Z":return None
                    assert after[1:]==current[1:] and lock.returncode is None
                    return raw==expected
                assert retry.await_exact_identity(exact,10,lambda:time.sleep(.1)) is True
                assert f.inspect()==f.container
                lock.stdin.write(f"BEGIN; SELECT pg_advisory_xact_lock({c['aid']}); SELECT 'LOCKED';\n".encode());lock.stdin.flush()
                raw=b"";deadline=time.monotonic()+7
                while raw!=b"\nLOCKED\n":
                    remaining=deadline-time.monotonic()
                    assert remaining>0 and select.select([lock.stdout],[],[],remaining)[0],"owned advisory readiness deadline"
                    chunk=os.read(lock.stdout.fileno(),32-len(raw))
                    assert chunk;raw+=chunk
                    assert b"\nLOCKED\n".startswith(raw),"unexpected advisory readiness marker"
                released=False
                def release():
                    nonlocal released
                    assert not released and exact() is True and f.inspect()==f.container
                    lock.stdin.write(b"COMMIT;\n\\q\n");lock.stdin.flush();assert lock.wait(timeout=5)==0
                    released=True
                yield release
            finally:
                try:
                    lock.stdin.close()
                    if lock.poll() is None:lock.wait(timeout=8)
                    assert lock.poll() is not None and retry.proc_stat(lock.pid) is None,"owned advisory process absence unproved"
                except BaseException as err:cleanup_errors.append(err);raise
                finally:lock.stdout.close()
        for port in ports:
            c=make();before=snapshot(f,c)
            with archive_lock(c) as release, ThreadPoolExecutor(max_workers=1) as pool:
                future=pool.submit(call,port,f,c)
                try:
                    time.sleep(.3);assert not future.done()
                finally:release()
                assert exact_wire(future.result(timeout=15),expected_reply(c))
            verify_one_ledger(c,before,snapshot(f,c))
        # Deterministic C-only overload within the original shared 2-job
        # deferred admission boundary: first request waits on exact archive
        # key; second is blocked by that task-lock holder. Prove both before
        # the third, using only an aggregate Boolean in the owned fixture.
        c=make();before=snapshot(f,c)
        with archive_lock(c) as release, ThreadPoolExecutor(max_workers=2) as pool:
            pending=[pool.submit(call,ports[1],f,c) for _ in range(2)]
            try:
                deadline=time.monotonic()+3.0
                while True:
                    assert all(not future.done() for future in pending),"C capacity wait returned early"
                    aid=c["aid"]
                    aggregate=f"""WITH holder AS (
                       SELECT pid FROM pg_locks WHERE locktype='advisory' AND granted AND classid=(({aid}::bigint>>32)::oid) AND objid=(({aid}::bigint&4294967295)::oid) AND objsubid=1
                      ), first_wait AS (
                       SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid
                       WHERE a.datname=current_database() AND a.wait_event_type='Lock' AND a.query='SELECT pg_advisory_xact_lock($1::bigint)'
                       AND l.locktype='advisory' AND NOT l.granted AND l.classid=(({aid}::bigint>>32)::oid) AND l.objid=(({aid}::bigint&4294967295)::oid) AND l.objsubid=1
                       AND EXISTS(SELECT 1 FROM holder h WHERE h.pid=ANY(pg_blocking_pids(a.pid)))
                      ), second_wait AS (
                       SELECT a.pid FROM pg_stat_activity a WHERE a.datname=current_database() AND a.wait_event_type='Lock'
                       AND a.query='SELECT runtime_owner=''rust'' AND status::text=''published'' FROM tasks WHERE id=$1::uuid FOR UPDATE'
                       AND EXISTS(SELECT 1 FROM first_wait w WHERE w.pid=ANY(pg_blocking_pids(a.pid)))
                      ) SELECT (SELECT count(*) FROM holder)=1 AND (SELECT count(*) FROM first_wait)=1 AND (SELECT count(*) FROM second_wait)=1"""
                    assert f.inspect()==f.container
                    remaining=deadline-time.monotonic();assert remaining>0,"owned lock wait observation deadline"
                    try:
                        waiting=subprocess.run(f.docker("exec","-e","PGOPTIONS=-c statement_timeout=1000",
                                f.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",aggregate),
                                env=f.env,check=True,capture_output=True,text=True,timeout=min(remaining,1.5)).stdout.strip()
                    except (subprocess.CalledProcessError,subprocess.TimeoutExpired):
                        raise RuntimeError("owned lock wait aggregate unavailable") from None
                    assert waiting in ("t","f")
                    if waiting=="t":break
                    assert time.monotonic()<deadline,"exact two owned C lock waits not proved"
                    time.sleep(.05)
                overload=call(ports[1],f,c)
                print("B84 deterministic overload diagnostic",overload[0],category(c,overload),overload[1]=="application/json",flush=True)
                assert exact_wire(overload,busy) and all(not future.done() for future in pending)
                assert snapshot(f,c)==before,"overload wrote before held archive release"
            finally:release()
            assert all(exact_wire(future.result(timeout=15),expected_reply(c)) for future in pending)
        after=snapshot(f,c);verify_one_ledger(c,before,after)
        assert exact_wire(call(ports[1],f,c),expected_reply(c)) and snapshot(f,c)==after
        print("PASS B84 deterministic two accepted C, one explicit shared-cap503, exact retry, one durable intent/ref",flush=True)
        for table in ("operation_inbox","storage_object_refs"):
            pred="NEW.runtime_engine='rust-historical-p2-append'" if table=="operation_inbox" else "NEW.owner_type='native_bilibili_p2'"
            f.sql(f"CREATE FUNCTION b84_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF {pred} THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$; CREATE TRIGGER b84_fail BEFORE INSERT ON {table} FOR EACH ROW EXECUTE FUNCTION b84_fail()")
            try:pair("valid",500)
            finally:f.sql(f"DROP TRIGGER b84_fail ON {table}; DROP FUNCTION b84_fail()")
        c=make();before=snapshot(f,c)
        assert call(ports[0],f,c,auth=False)==call(ports[1],f,c,auth=False)
        assert snapshot(f,c)==before
        # Existing native route admission and cross-runtime replay only, using
        # borrowed synthetic seed; no old fixture main, no actual media bytes.
        os.environ["VIDEOROLL_RUST_TEST_BINARY"]=str(bins[0]);os.environ["VIDEOROLL_C_TEST_BINARY"]=str(bins[1])
        import source_recovery_differential as rec
        rec.sql=f.sql
        import bilibili_p2_admission_differential as native
        for i,port in enumerate(ports):
            aid+=100;t,p,d,key=native.seed(aid)
            case={"task":t,"pub":p,"dub":d,"key":key,"aid":aid}
            first=call(port,f,case);assert first[0]==200
            ledger=native_snapshot(f,case)
            assert call(ports[1-i],f,case)==first and native_snapshot(f,case)==ledger

        # Native accepted key taxonomy and original-layout proof. No media is
        # decoded or executed: only tiny marker bytes under the owned API roots.
        marker=b"fictional P2 proof marker"
        digest=hashlib.sha256(marker).hexdigest()
        native_count=0
        def native_case(engine,mode):
            nonlocal aid
            aid+=100;t,p,d,key=native.seed(aid,legacy=mode.startswith("legacy"))
            if mode.startswith("v2"):
                old=key
                key={"v2_unknown":f"v2/unknown/{uid()}/opaque","v2_unparseable":f"v2/dubbing/not-a-uuid/opaque-{t}",
                     "v2_same_no_leaf":f"v2/dubbing/{t}","v2_no_owner":f"v2/opaque-{t}",
                     "v2_foreign":f"v2/dubbing/{uid()}/opaque"}[mode]
                # Each engine owns its distinct fixture key; preserve the
                # absent/unparseable owner branch, not a global PK collision.
                assert f.sql(f"SELECT count(*) FROM storage_objects WHERE storage_key={lit(key)}")=="0"
                f.sql(f"DELETE FROM storage_object_refs WHERE storage_key={lit(old)}; UPDATE assets SET storage_key={lit(key)} WHERE task_id='{t}' AND storage_key={lit(old)}; UPDATE storage_objects SET storage_key={lit(key)} WHERE storage_key={lit(old)}; UPDATE operation_inbox SET dubbing_output_video_key={lit(key)} WHERE id='{d}'; INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES({lit(key)},'task','{t}','video_dubbed')")
            if mode.startswith("legacy"):
                size=len(marker);saved=digest.upper() if mode in ("legacy_valid","legacy_replay","legacy_retry") else digest
                if mode=="legacy_bad_checksum":saved="b"*64
                if mode=="legacy_bad_size":size+=1
                # Old object identity is strict lowercase; asset checksum is
                # ASCII-case-insensitive. Start retention short and no task ref.
                actual_size=0 if mode=="legacy_empty" else len(marker)
                regsha=digest.upper() if mode=="legacy_registry_upper" else digest
                f.sql(f"UPDATE assets SET sha256={lit(saved)},size_bytes={size} WHERE task_id='{t}' AND storage_key={lit(key)}; UPDATE storage_objects SET checksum_sha256={lit(regsha)},size_bytes={actual_size},retain_until='2026-01-02' WHERE storage_key={lit(key)}; DELETE FROM storage_object_refs WHERE storage_key={lit(key)} AND owner_type='task'")
                path=root/engine/key
                if mode!="legacy_missing":
                    path.parent.mkdir(parents=True)
                    if mode=="legacy_dir":path.mkdir()
                    elif mode=="legacy_symlink":path.symlink_to(root/"not-present")
                    elif mode=="legacy_empty":path.touch()
                    else:path.write_bytes(marker)
            return (t,p,d,key),{"task":t,"pub":p,"dub":d,"key":key,"aid":aid}
        for mode,want in (("v2_unknown",200),("v2_unparseable",200),("v2_same_no_leaf",200),("v2_no_owner",200),("v2_foreign",409),
                          ("legacy_valid",200),("legacy_missing",500),("legacy_dir",409),("legacy_symlink",400),("legacy_empty",409),
                          ("legacy_bad_checksum",409),("legacy_bad_size",409),("legacy_registry_upper",409)):
            answers=[]
            for engine,port in zip(("rust","c"),ports):
                n,c=native_case(engine,mode);before=native_snapshot(f,c)
                ans=call(port,f,c);assert ans[0]==want,(mode,engine,ans[0],want)
                after=native_snapshot(f,c)
                if want==200:
                    assert ans[2]=={"publish_job_id":c["pub"],"dubbing_job_id":c["dub"],"aid":aid,"state":"queued","attempt":1}
                    if mode.startswith("legacy"):
                        obj=next(x for x in after["objects"] if x["storage_key"]==c["key"])
                        assert obj["checksum_sha256"]==digest and obj["size_bytes"]==len(marker)
                        assert any(x["role"]=="video_dubbed" and x["owner_id"]==c["task"] for x in after["refs"])
                        until=datetime.fromisoformat(obj["retain_until"])
                        assert abs((until-datetime.now(timezone.utc)).total_seconds()-172800)<300
                    else:assert after["objects"]==before["objects"]
                    assert call(port,f,c)==ans and native_snapshot(f,c)==after
                else:assert after==before,(mode,engine,"unexpected ledger write")
                answers.append(native_norm(c,before,(0,None,None))+native_norm(c,after,ans))
            assert wire(answers[0],answers[1]),(mode,"native full wire/ledger mismatch");native_count+=1
        replays=[]
        for engine,port in zip(("rust","c"),ports):
            n,c=native_case(engine,"legacy_replay");t,p,d,key=n
            stages=[]
            first=call(port,f,c);assert first[0]==200
            stages.extend(native_norm(c,native_snapshot(f,c),first))
            # Existing active replay must DROP the provisional pin/retention
            # transaction, while a failed intent retry commits it.
            for retrying in (False,True):
                if retrying:f.sql(f"UPDATE operation_inbox SET p2_state='failed' WHERE id='{p}'")
                f.sql(f"UPDATE storage_objects SET retain_until='2026-01-02' WHERE storage_key={lit(key)}; DELETE FROM storage_object_refs WHERE storage_key={lit(key)} AND owner_type='task'")
                before=native_snapshot(f,c);ans=call(port,f,c);after=native_snapshot(f,c)
                assert ans[0]==200
                if not retrying:assert ans==first and after==before
                else:
                    assert ans[2]["attempt"]==2 and after["append"]["attempt"]==2
                    assert any(x["role"]=="video_dubbed" and x["owner_id"]==t for x in after["refs"])
                    obj=next(x for x in after["objects"] if x["storage_key"]==key)
                    until=datetime.fromisoformat(obj["retain_until"])
                    assert abs((until-datetime.now(timezone.utc)).total_seconds()-172800)<300
                stages.extend(native_norm(c,before,(0,None,None))+native_norm(c,after,ans))
            replays.append(stages)
        assert wire(replays[0],replays[1]),"native full replay/retry ledger mismatch"
        # Late original-layout append ref failure also rolls back the staged
        # retention and task ref (no partial pin).
        f.sql("CREATE FUNCTION b84_native_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.owner_type='native_bilibili_p2' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$; CREATE TRIGGER b84_native_fail BEFORE INSERT ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION b84_native_fail()")
        try:
            rollbacks=[]
            for engine,port in zip(("rust","c"),ports):
                n,c=native_case(engine,"legacy_valid");before=native_snapshot(f,c)
                ans=call(port,f,c);after=native_snapshot(f,c)
                assert ans[0]==500 and after==before
                rollbacks.append(native_norm(c,after,ans))
            assert wire(rollbacks[0],rollbacks[1]),"native rollback full wire/ledger mismatch"
        finally:f.sql("DROP TRIGGER b84_native_fail ON storage_object_refs; DROP FUNCTION b84_native_fail()")
        # Native-specific regressions from the retired fixture; keep its
        # old helper functions as pinned seed libraries, never its old main.
        def native_make(**kwargs):
            nonlocal aid
            aid+=100
            t,p,d,key=native.seed(aid,**kwargs)
            return {"task":t,"pub":p,"dub":d,"key":key,"aid":aid}
        def native_expected(c,*,dub=None,attempt=1):
            e=expected_reply(c)
            return (e[0],e[1],dict(e[2],dubbing_job_id=c["dub"] if dub is None else dub,attempt=attempt))
        def native_commit(c,before,after,*,dub=None,key=None,attempt=1):
            dub=c["dub"] if dub is None else dub
            key=c["key"] if key is None else key
            assert all(after[k]==before[k] for k in before if k not in ("ops","refs","append")),"native unrelated physical row changed"
            assert len(after["ops"])==len(before["ops"])
            prior={row["id"]:row for row in before["ops"]}
            assert set(prior)=={row["id"] for row in after["ops"]}
            for row in after["ops"]:
                old=prior[row["id"]]
                if row["id"]==c["pub"]:
                    assert {k:v for k,v in row.items() if not k.startswith("p2_") and k!="updated_at"}=={k:v for k,v in old.items() if not k.startswith("p2_") and k!="updated_at"}
                else:assert row==old
            def is_append_ref(row):return row["owner_type"]=="native_bilibili_p2" and row["owner_id"]==c["pub"]
            old_refs=[row for row in before["refs"] if not is_append_ref(row)]
            assert [row for row in after["refs"] if not is_append_ref(row)]==old_refs
            refs=[row for row in after["refs"] if is_append_ref(row)]
            assert len(refs)==1 and refs[0]["role"]=="p2_video" and refs[0]["storage_key"]==key
            append=after["append"];assert append is not None
            assert all(append[name]==value for name,value in {"task_id":c["task"],"publish_job_id":c["pub"],"dubbing_job_id":dub,"output_video_key":key,"aid":c["aid"],"state":"queued","attempt":attempt,"title":"【中配】Fixture"}.items())
            for name in ("uploaded_filename","uploaded_cid","last_error","operator_evidence","claimed_at","finished_at"):
                assert append[name] is None
            if before["append"] is not None:assert append["created_at"]==before["append"]["created_at"]
        # One initial native pair establishes a complete positive reference
        # (all new p2 fields, old rows and unrelated tables compared).
        positive=[]
        for engine,port in zip(("rust","c"),ports):
            c=native_make();before=native_snapshot(f,c);ans=call(port,f,c);after=native_snapshot(f,c)
            assert exact_wire(ans,native_expected(c));native_commit(c,before,after)
            positive.append(native_norm(c,before,(0,None,None))+native_norm(c,after,ans))
        assert wire(positive[0],positive[1])
        native_reference=positive[0]
        # Existing native title and terminal-state rules on shared exact rows.
        c=native_make();before=native_snapshot(f,c);ans=call(ports[0],f,c);after=native_snapshot(f,c)
        assert exact_wire(ans,native_expected(c));native_commit(c,before,after)
        assert exact_wire(call(ports[1],f,c),ans) and native_snapshot(f,c)==after
        conflict={"detail":"conflict: P2 append already exists; unknown/published edits must not be repeated"}
        def same_refusal(c,code,detail=None,**kwargs):
            before=native_snapshot(f,c);answers=[call(port,f,c,**kwargs) for port in ports]
            assert exact_wire(answers[0],answers[1]) and answers[0][0]==code,"native refusal wire mismatch"
            if detail is not None:assert answers[0][2]==detail
            assert native_snapshot(f,c)==before,"native refusal changed ledger"
        same_refusal(c,409,conflict,body={"dubbing_job_id":c["dub"],"title":"Different"})
        for state in ("queued","uploading","uploaded","submitting","unknown","published","failed"):
            f.sql(f"UPDATE vr2_bilibili_p2_appends SET state='{state}',attempt=32 WHERE publish_job_id='{c['pub']}'")
            before=native_snapshot(f,c)
            if state in ("queued","uploading","uploaded","submitting"):
                expected=native_expected(c,attempt=32);expected=(expected[0],expected[1],dict(expected[2],state=state))
                assert all(exact_wire(call(port,f,c),expected) for port in ports) and native_snapshot(f,c)==before
            else:same_refusal(c,409,{"detail":"conflict: P2 attempt limit exceeded"} if state=="failed" else conflict)
        # Typed Axum error text contains Serde field/location detail; existing C
        # generic rejection is a known explicit body hold, not exact wire.
        typed=[("missing",{}),("null",{"dubbing_job_id":None}),("invalid UUID",{"dubbing_job_id":"bad"}),
               ("extra",{"dubbing_job_id":c["dub"],"extra":1}),("title type",{"dubbing_job_id":c["dub"],"title":1})]
        for label,body in typed+[("duplicate",None)]:
            before=native_snapshot(f,c)
            raw=('{"dubbing_job_id":"'+c["dub"]+'","dubbing_job_id":"'+c["dub"]+'"}').encode() if label=="duplicate" else None
            answers=[call(port,f,c,body,raw=raw) for port in ports]
            assert answers[0][:2]==answers[1][:2]==(422,"text/plain; charset=utf-8"),"native typed status/MIME mismatch"
            prefix="Failed to deserialize the JSON body into the target type"
            assert isinstance(answers[0][2],str) and answers[0][2].startswith(prefix) and answers[1][2]==prefix
            assert native_snapshot(f,c)==before
        same_refusal(c,400,path_task="bad")
        same_refusal(c,400,path_pub="bad")
        same_refusal(c,415,mime=None)
        same_refusal(c,401,auth=False)
        print("PASS B84 native active/terminal/title replay, six typed status/MIME with explicit generic-detail hold, canonical path/MIME/auth refusals",flush=True)
        # Business guard pairs are independently seeded per engine. Compare
        # complete normalized before/after ledger and exact returned body.
        guards=[
            ("owner",{"owner":"python"},None,"P2 requires verified same-task YouDub, current original video and current SRT"),
            ("no SRT",{"srt":False},None,"P2 requires verified same-task YouDub, current original video and current SRT"),
            ("not live",{"storage":"deleting"},None,"P2 requires verified same-task YouDub, current original video and current SRT"),
            ("dub failed",{"dubstate":"failed"},None,"P2 requires verified same-task YouDub, current original video and current SRT"),
            ("P1 failed",{"pubstate":"failed"},None,"original archive must be confirmed published"),
            ("receipt not native",{"receipt":{"native_bilibili":False}},None,"P2 append requires a confirmed native Bilibili single-part P1"),
            ("receipt parts2",{"receipt":{"native_bilibili":True,"confirmed":True,"parts":2,"aid":2,"bvid":"BVx"}},None,"P2 append requires a confirmed native Bilibili single-part P1"),
            ("receipt aid missing",{"receipt":{"native_bilibili":True,"confirmed":True,"parts":1,"bvid":"BVx"}},None,"confirmed P1 has no Bilibili aid"),
            ("stale raw",{},"dubbing_source_video_key","P2 requires verified same-task YouDub, current original video and current SRT"),
            ("stale SRT",{},"dubbing_source_srt_key","P2 requires verified same-task YouDub, current original video and current SRT")]
        for label,kwargs,stale,detail in guards:
            observations=[]
            for engine,port in zip(("rust","c"),ports):
                c=native_make(**kwargs)
                if stale is not None:
                    assert stale in ("dubbing_source_video_key","dubbing_source_srt_key")
                    f.sql(f"UPDATE operation_inbox SET {stale}='v2/stale' WHERE id='{c['dub']}'")
                before=native_snapshot(f,c);ans=call(port,f,c)
                assert ans[0]==409 and ans[2]=={"detail":"conflict: "+detail},(label,engine,"native guard mismatch")
                assert native_snapshot(f,c)==before
                observations.append(native_norm(c,before,ans))
            assert wire(observations[0],observations[1]),(label,"native full guard wire/ledger mismatch")
        for title in ("x"*81,"bad\ncontrol"):
            c=native_make();same_refusal(c,400,{"detail":"invalid input: P2 title must contain 1–80 printable characters"},body={"dubbing_job_id":c["dub"],"title":title})
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms','{\"bilibili\":false}',1)")
        try:
            setting=f.sql("SELECT to_jsonb(s)::text FROM app_settings s WHERE key='publish.platforms'")
            c=native_make();same_refusal(c,409,{"detail":"conflict: native Bilibili publishing disabled"})
            assert f.sql("SELECT to_jsonb(s)::text FROM app_settings s WHERE key='publish.platforms'")==setting
        finally:f.sql("DELETE FROM app_settings WHERE key='publish.platforms'")
        # Parallel Echo may legitimately have no original SRT.
        parallels=[]
        for engine,port in zip(("rust","c"),ports):
            c=native_make(srt=False,parallel=True);before=native_snapshot(f,c);ans=call(port,f,c);after=native_snapshot(f,c)
            assert exact_wire(ans,native_expected(c));native_commit(c,before,after)
            parallels.append(native_norm(c,before,(0,None,None))+native_norm(c,after,ans))
        assert wire(parallels[0],parallels[1])
        # Distinct verified output replaces old P2 ref and resets every
        # receipt/evidence/clock field only when the prior attempt failed.
        replacements=[]
        for engine,port in zip(("rust","c"),ports):
            c=native_make();before=native_snapshot(f,c);first=call(port,f,c);after=native_snapshot(f,c)
            assert exact_wire(first,native_expected(c));native_commit(c,before,after)
            t,p=c["task"],c["pub"];nd,nw=uid(),uid();nk=f"v2/dubbing/{t}/retry.mp4"
            c["retry_dub"]=nd;c["retry_key"]=nk
            assert f.sql(f"SELECT count(*) FROM storage_objects WHERE storage_key={lit(nk)}")=="0"
            f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                VALUES('{nw}','{t}',3,'succeeded','dubbing','{{}}');
                INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
                VALUES('{nd}','{nw}','{t}','dubbing',3,'fixture:{nd}','succeeded','{{}}',now());
                INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uid()}','{t}','video_dubbed','{nk}');
                INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
                VALUES('{nk}','{'b'*64}',100,'live',now()+interval '2 days');
                UPDATE operation_inbox SET dubbing_source_video_key='v2/raw/{t}/raw.mp4',
                dubbing_source_srt_key='v2/sub/{t}/subtitle.srt',dubbing_output_video_key='{nk}',
                dubbing_model_job_id='{uid()}',dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id='{nd}'""")
            req={"dubbing_job_id":nd}
            same_refusal(c,409,conflict,body=req)
            f.sql(f"""UPDATE vr2_bilibili_p2_appends SET state='failed',uploaded_filename='old',uploaded_cid=123,last_error='fixture',
                operator_evidence='{{"fixture":true}}',claimed_at=now(),finished_at=now() WHERE publish_job_id='{p}'""")
            before=native_snapshot(f,c);ans=call(port,f,c,req);after=native_snapshot(f,c)
            assert exact_wire(ans,native_expected(c,dub=nd,attempt=2));native_commit(c,before,after,dub=nd,key=nk,attempt=2)
            assert exact_wire(call(ports[1 if engine=="rust" else 0],f,c,req),ans) and native_snapshot(f,c)==after
            replacements.append(native_norm(c,before,(0,None,None))+native_norm(c,after,ans))
        assert wire(replacements[0],replacements[1])
        print("PASS B84 native ten guarded pairs, two title errors, platform-disabled refusal, parallel no-SRT pair, failed replacement proof/full ledger",flush=True)
        # Preserve old native six-way and archive ownership race qualification.
        native_mixed_busy=0
        for labels,allow_busy in ((("rust","c")*3,True),(("rust","rust","c","rust","rust","c"),False)):
            c=native_make();before=native_snapshot(f,c)
            with ThreadPoolExecutor(max_workers=6) as pool:answers=list(pool.map(lambda engine:call(ports[0 if engine=="rust" else 1],f,c),labels))
            print("B84 native mixed diagnostic",[(engine,ans[0],category(c,ans),ans[1]=="application/json") for engine,ans in zip(labels,answers)],flush=True)
            refused=0
            for engine,ans in zip(labels,answers):
                if not exact_wire(ans,native_expected(c)):
                    assert allow_busy and engine=="c" and exact_wire(ans,busy)
                    refused+=1
            assert refused<labels.count("c") and (allow_busy or refused==0)
            native_mixed_busy+=refused
            after=native_snapshot(f,c);native_commit(c,before,after)
            assert wire(native_norm(c,before,(0,None,None))+native_norm(c,after,native_expected(c)),native_reference)
            for _ in range(refused):assert exact_wire(call(ports[1],f,c),native_expected(c)) and native_snapshot(f,c)==after
        aid+=100
        races=[]
        for _ in range(2):
            t,p,d,key=native.seed(aid)
            c={"task":t,"pub":p,"dub":d,"key":key,"aid":aid}
            races.append((c,native_snapshot(f,c)))
        with ThreadPoolExecutor(max_workers=2) as pool:
            futures=[pool.submit(call,port,f,c) for port,(c,_) in zip(ports,races)]
            outcomes=[future.result(timeout=25) for future in futures]
        assert sorted(ans[0] for ans in outcomes)==[200,409]
        for port,(c,before),ans in zip(ports,races,outcomes):
            after=native_snapshot(f,c)
            if ans[0]==200:
                assert exact_wire(ans,native_expected(c));native_commit(c,before,after)
                assert wire(native_norm(c,before,(0,None,None))+native_norm(c,after,ans),native_reference)
                assert exact_wire(call(port,f,c),ans) and native_snapshot(f,c)==after
            else:
                assert exact_wire(ans,(409,"application/json",{"detail":"conflict: another P2 intent owns the archive"})) and after==before
                assert exact_wire(call(port,f,c),ans) and native_snapshot(f,c)==before
        assert f.sql(f"SELECT count(*) FROM vr2_bilibili_p2_appends WHERE aid={aid}")=="1"
        # Both immediate and deferred (COMMIT-time) native append-ref errors.
        for deferred in (False,True):
            clause="CONSTRAINT TRIGGER b84_old_fault AFTER INSERT ON storage_object_refs DEFERRABLE INITIALLY DEFERRED" if deferred else "TRIGGER b84_old_fault BEFORE INSERT ON storage_object_refs"
            f.sql("""CREATE FUNCTION b84_old_fault() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN
                  IF NEW.owner_type='native_bilibili_p2' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$;""")
            f.sql("CREATE "+clause+" FOR EACH ROW EXECUTE FUNCTION b84_old_fault()")
            fault_cases=[];failure=[]
            try:
                for engine,port in zip(("rust","c"),ports):
                    c=native_make();before=native_snapshot(f,c);ans=call(port,f,c)
                    assert ans[0]==500 and native_snapshot(f,c)==before
                    failure.append(native_norm(c,before,ans));fault_cases.append((port,c,before))
                assert wire(failure[0],failure[1])
            finally:f.sql("DROP TRIGGER b84_old_fault ON storage_object_refs; DROP FUNCTION b84_old_fault()")
            for port,c,before in fault_cases:
                ans=call(port,f,c);after=native_snapshot(f,c)
                assert exact_wire(ans,native_expected(c));native_commit(c,before,after)
                assert wire(native_norm(c,before,(0,None,None))+native_norm(c,after,ans),native_reference)
        print("PASS B84 native six-way groups, explicit shared-cap refusals",native_mixed_busy,"same-aid one winner, immediate/deferred rollback and retry; optional old 16-way stress held",flush=True)
        assert f.sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        print(f"PASS B84 historical exact {count} HTTP/ledger pairs, replay states7, 3R+3C group ({mixed_busy} explicit busy holds), 4R+2C exact group, deterministic C overload+retry, two archive advisory, two native admission/replays, {native_count} native proof pairs, replay pin rollback/failed retry and late ref rollback; no Worker/media execution",flush=True)
        # Stop enabled pair exactly once before the disabled-gate regression.
        stop_all()
        disabled=[start(b,engine,False) for b,engine in zip(bins,("rust-disabled","c-disabled"))]
        c=make();before=snapshot(f,c);responses=[call(port,f,c) for port in disabled]
        assert responses[0]==responses[1] and responses[0][0]==409 and snapshot(f,c)==before
        print("PASS B84 native-only gate refusal; unchanged ledger",flush=True)
    finally:
        errors=cleanup_errors.copy()
        if launch_uncertain:errors.append(RuntimeError("uncertain owned API launch"))
        try:stop_all()
        except BaseException as err:errors.append(err)
        try:f.close();assert f.inspect() is None
        except BaseException as err:errors.append(err)
        try:
            st=root.lstat()
            assert stat.S_ISDIR(st.st_mode) and (st.st_dev,st.st_ino,st.st_uid)==(initial.st_dev,initial.st_ino,initial.st_uid)
            assert retry.identity(root)==f.root_id
            hashes();helper_hashes()
        except BaseException as err:errors.append(err)
        if errors:
            print("PRIVATE_FIXTURE_CLEANUP_OR_TRACE_UNCERTAIN_ROOT_RETAINED",flush=True)
            raise errors[0]
        shutil.rmtree(root)
    print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
