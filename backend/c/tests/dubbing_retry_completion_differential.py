#!/usr/bin/env python3
"""Canonical actual Rust/C dubbing retry admission only, never run a Worker."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import stat
import subprocess
import tempfile
import time
from uuid import UUID, uuid4, uuid5, NAMESPACE_OID

import subtitle_resume_action_differential as base
import canonical_import_presets_wire as wire
from knowledge_canonical_get_differential import namespace_check, PATH, request as health

def identity(path):
    s=path.lstat()
    assert stat.S_ISDIR(s.st_mode) and path.resolve(strict=True)==path
    return (s.st_dev,s.st_ino,s.st_uid,s.st_gid,stat.S_IMODE(s.st_mode))

class OwnedPG(base.OwnedPG):
    def __init__(self,root,env):
        super().__init__(root,env)
        self.root_id=identity(self.root);self.sock_id=identity(self.sock)
        assert self.root_id[2:4]==(os.geteuid(),os.getegid())
        assert self.sock_id[2:]==(os.geteuid(),os.getegid(),0o777)
    def inspect(self):
        assert identity(self.root)==self.root_id
        current=identity(self.sock)
        assert current[:2]==self.sock_id[:2]
        owner=super().inspect()
        if owner is not None:
            info=json.loads(subprocess.run(self.docker("inspect","--type","container",owner),
                env=self.env,check=True,capture_output=True,text=True,timeout=15).stdout)[0]
            binds=[m for m in info["Mounts"] if m["Type"]=="bind"]
            assert len(binds)==1 and binds[0]["Source"]==str(self.sock) and binds[0]["Destination"]=="/var/run/postgresql" and binds[0]["RW"] is True
            # Pinned pg18 entrypoint can chown/chmod the exact same socket inode.
            assert current==self.sock_id or current[2:]==(999,0,0o1775)
        return owner

# Process identity/sole reaper pattern from the reviewed B77 fixture.
# Metadata-only group scan; argv/netns reads are only of our owned leader.
def proc_stat(pid):
    try:raw=Path(f"/proc/{pid}/stat").read_text()
    except (FileNotFoundError,ProcessLookupError):return None
    values=raw.rsplit(")",1)[1].split()
    return values[0],int(values[2]),int(values[3]),int(values[19])

def group_absent(group):
    for p in Path("/proc").iterdir():
        if p.name.isdigit():
            st=proc_stat(int(p.name))
            if st is not None and (st[1]==group or st[2]==group):return False
    return True

# A stable leader can briefly expose a partial cmdline during startup.
# Pending means retry only; it is never sufficient for HTTP or signaling.
def exact_argv(raw,expected):
    return raw==expected

def await_exact_identity(probe,tries,pause):
    assert tries>0
    for i in range(tries):
        state=probe()
        assert state is True or state is False or state is None
        if state is not False:return state
        if i+1<tries:pause()
    return False

def identity_vectors():
    expected=bytes((0,)).join((b"/synthetic/strace",b"-ff",b"/synthetic/api"))+bytes((0,))
    assert exact_argv(expected,expected)
    for other in (b"",expected[:-1],expected+bytes((0,)),expected.replace(b"-ff",b"-f")):
        assert not exact_argv(other,expected)
    seen=[];values=iter((b"",expected[:-1],expected))
    def probe():
        raw=next(values);seen.append(1);return exact_argv(raw,expected)
    pauses=[]
    assert await_exact_identity(probe,3,lambda:pauses.append(1)) is True
    assert len(seen)==3 and len(pauses)==2
    seen.clear();pauses.clear()
    def pending():seen.append(1);return False
    assert await_exact_identity(pending,2,lambda:pauses.append(1)) is False
    assert len(seen)==2 and len(pauses)==1
    assert await_exact_identity(lambda:None,3,lambda:None) is None
    def changed():raise RuntimeError("synthetic identity changed")
    try:await_exact_identity(changed,3,lambda:None)
    except RuntimeError:pass
    else:raise AssertionError("changed identity must not be retried")
    print("PASS owned identity exact-byte and bounded pending/exhaustion vectors (synthetic, not kernel timing proof)",flush=True)

class OwnedApi:
    def __init__(self,binary,root,db,token,env):
        self.root=root;self.root_id=identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        strace=shutil.which("strace",path=PATH)
        assert strace is not None
        self.strace_exe=str(Path(strace).resolve(strict=True))
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
        argv=[str(binary),"api"];trace=root/"trace"
        api_env=dict(env,HOME=str(root),DATABASE_URL=db,VIDEOROLL_V2_STORAGE_ROOT=str(root),
            VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=token,
            VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
            VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
            VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false")
        log=(root/"api.log").open("wb")
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                   "-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        try:p=subprocess.Popen(self.cmd,env=api_env,stdout=log,stderr=log,start_new_session=True)
        except BaseException:log.close();raise
        self.instance=(p,log,port,trace,argv)
        try:self.leader=proc_stat(p.pid)
        except (OSError,ValueError,IndexError):self.leader=None

    def identity_probe(self):
        # None=gone/zombie (reap only), False=stable but pending exact argv,
        # True=exact entire owned leader. A changed identity raises immediately.
        p,_,_,_,_=self.instance
        st=proc_stat(p.pid)
        if st is None or st[0]=="Z":return None
        assert self.leader is not None and st[1:]==self.leader[1:] and st[1:3]==(p.pid,p.pid) and p.returncode is None
        try:
            assert os.readlink(f"/proc/{p.pid}/exe")==self.strace_exe,"owned strace executable changed"
            assert os.readlink(f"/proc/{p.pid}/ns/net")==self.netns and os.readlink(f"/proc/{p.pid}/ns/mnt")==self.mntns
            # Capped read: one byte beyond expected length is enough to reject
            # an overlong cmdline; a partial read is also never authorized.
            with open(f"/proc/{p.pid}/cmdline","rb") as f:raw=f.read(len(self.expected_argv)+1)
        except (FileNotFoundError,ProcessLookupError):
            after=proc_stat(p.pid)
            if after is None or after[0]=="Z":return None
            raise
        after=proc_stat(p.pid)
        if after is None or after[0]=="Z":return None
        assert after[1:]==st[1:] and p.returncode is None,"owned leader identity changed during observation"
        if exact_argv(raw,self.expected_argv):return True
        self.argv_mismatches+=1
        prefix=0
        for a,b in zip(raw,self.expected_argv):
            if a!=b:break
            prefix+=1
        self.last_argv_observation=(len(raw),len(self.expected_argv),prefix,raw.endswith(bytes((0,))))
        return False

    def report_argv_pending(self):
        if self.argv_mismatches:
            print("B81 owned argv pending observations",self.argv_mismatches,
                  "last capped-length/expected-length/prefix/final-NUL",self.last_argv_observation,flush=True)

    def wait_ready(self):
        p,_,port,*_=self.instance
        assert self.leader is not None and self.leader[1:3]==(p.pid,p.pid)
        for _ in range(150):
            observed=self.identity_probe()
            assert observed is not None,"owned API exited"
            if observed is True:
                try:
                    if health(port,"/health")[0]==200:
                        after=self.identity_probe()
                        assert after is not None,"owned API exited after health"
                        if after is True:
                            self.report_argv_pending()
                            return
                except (OSError,http.client.HTTPException):pass
            time.sleep(.1)
        self.report_argv_pending()
        raise AssertionError("owned API unavailable or exact argv never observed")

    def signal_if_exact(self,sig):
        state=await_exact_identity(self.identity_probe,10,lambda:time.sleep(.1))
        if state is False:
            self.report_argv_pending()
            raise AssertionError("owned strace argv still pending; no signal")
        if state is True:
            # Final independent exact recheck directly before the signal.
            state=self.identity_probe()
            if state is False:
                self.report_argv_pending()
                raise AssertionError("owned strace argv pending at signal; no signal")
            if state is True:
                try:os.killpg(self.instance[0].pid,sig)
                except ProcessLookupError:pass

    def stop(self):
        assert not self.attempted;self.attempted=True
        p,log,*_=self.instance
        try:
            assert identity(self.root)==self.root_id
            self.signal_if_exact(signal.SIGTERM)
            try:p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.signal_if_exact(signal.SIGKILL)
                p.wait(timeout=5)
            self.absent=group_absent(p.pid)
            assert self.absent,"owned process group absence unproved; no repeated signal"
        finally:log.close()

    def trace(self,pg):
        assert identity(self.root)==self.root_id
        wire.trace_check(self.instance,pg.sock)

INVALID="conflict: P2 retry requires intact original audio handoff evidence"
FAILED="conflict: P2 retry requires failed render without committed output or live lease"
PUB_BLOCK="conflict: publication evidence blocks P2 retry"
P1_INVALID="conflict: post-publication dubbing requires one confirmed native Bilibili P1"
P1_BLOCK="conflict: another active or uncertain publication/workflow owns this task"
sql,lit=base.sql,base.lit

def js(value):return lit(json.dumps(value))+"::jsonb"

def request(port,t,j,token,auth=True):
    assert str(UUID(t))==t and str(UUID(j))==j
    h={"x-videoroll-v2-internal-token":token} if auth else {}
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=20)
    try:
        conn.request("POST",f"/api/v1/tasks/{t}/dubbing_jobs/{j}/retry",body=b"ignored",headers=h)
        rsp=conn.getresponse();raw=rsp.read(65537)
        assert len(raw)<=65536 and rsp.getheader("Location") is None
        assert rsp.getheader("Content-Type").split(";",1)[0].lower()=="application/json"
        return rsp.status,json.loads(raw)
    finally:conn.close()

def call(port,item,token,auth=True):
    return request(port,item["t"],item["j"],token,auth)

def physical(item):
    t=item["t"]
    result=base.physical(t)
    result["render"]=json.loads(sql(f"SELECT coalesce(jsonb_agg(to_jsonb(e) ORDER BY id),'[]') FROM render_executions e WHERE task_id='{t}'"))
    # Include all six workflow-owned proof objects, even non-asset intermediates.
    result["objects"]=json.loads(sql(f"""SELECT coalesce(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]')
        FROM storage_objects o WHERE storage_key IN (SELECT storage_key FROM assets WHERE task_id='{t}')
        OR storage_key LIKE 'v2/dubbing/{t}/%' OR storage_key LIKE 'raw/{t}/%' OR storage_key LIKE 'sub/{t}/%'"""))
    return result

def normalized(item,data):
    replacements={}
    for k in ("e","model"):
        if item.get(k):replacements[item[k]]=k.upper()
    def visit(x):
        if isinstance(x,dict):return {k:visit(v) for k,v in x.items()}
        if isinstance(x,list):return [visit(v) for v in x]
        if isinstance(x,str):
            for a,b in replacements.items():x=x.replace(a,b)
        return x
    return base.norm(item["t"],visit(data))

def reject(port,item,token,code,detail,auth=True):
    before=physical(item);answer=call(port,item,token,auth)
    assert answer==(code,{"detail":detail}),(code,answer)
    assert physical(item)==before,"refusal changed ledger"

def render_seed(root,*,config=None):
    cfg={"after_render_publish":{"old":True},"after_render_input":{"old":True},
         "auto_publish":True,"auto_publish_platforms":["bilibili"],"keep":17} if config is None else config
    t,old=base.seed(assets=(),flows=(("failed","dubbing","failed",cfg),))
    w,j=old[0];e,model=str(uuid4()),str(uuid4())
    prefix=f"v2/dubbing/{t}/{j}/"
    keys=[f"raw/{t}/marker.mp4",prefix+"audio.wav",prefix+"text.ass",prefix+"text.srt",
          prefix+"voice.wav",f"sub/{t}/source.srt"]
    roles=["input","audio","ass","srt"]
    refs=["input","dubbing_audio","dubbing_ass","dubbing_aligned_srt","dubbing_audio","source_srt"]
    fields=["input_key","audio_key","ass_key","srt_key","voice_key","dubbing_source_srt_key"]
    request_spec={"dubbing_model_job_id":model};artifacts=[];assets={}
    for i,(key,ref,field) in enumerate(zip(keys,refs,fields)):
        data=("owned synthetic proof "+str(i)).encode()
        path=root/key;assert path.is_relative_to(root);path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data)
        digest=hashlib.sha256(data).hexdigest()
        request_spec[field]=key
        if i<4:artifacts.append({"role":roles[i],"storage_key":key,"sha256":digest,"size_bytes":len(data)})
        else:request_spec[("voice_sha256","dubbing_source_srt_sha256")[i-4]]=digest
        if i in (0,5):
            aid=str(uuid4());assets[i]=aid;kind="video_raw" if i==0 else "subtitle_srt"
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
                f" VALUES('{aid}','{t}','{kind}',{lit(key)},'{digest}',{len(data)})")
        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
            f" VALUES({lit(key)},'{digest}',{len(data)},'live',now());"
            f" INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES({lit(key)},'workflow','{w}',{lit(ref)})")
    spec={"mode":"dub_burn_in","task_id":t,"render_job_id":j,"request":request_spec,"artifacts":artifacts}
    sql(f"UPDATE tasks SET error_code='V2_REMOTE_RENDER_FAILED' WHERE id='{t}';"
        f" UPDATE vr2_jobs SET external_ticket='{e}',last_error='old',attempts=5,finished_at=now() WHERE id='{j}';"
        f" UPDATE vr2_workflows SET last_error='old' WHERE id='{w}';"
        f" INSERT INTO render_executions(id,job_id,task_id,workflow_id,state,mode,render_spec,runtime_engine,"
        f" attempt,fence_token,progress,metrics,output_json,error_message,log_tail,finished_at,heartbeat_at)"
        f" VALUES('{e}','{j}','{t}','{w}','failed','dub_burn_in',{js(spec)},'rust-v2',3,'old-fence',55,"
        f" '{{\"old\":1}}','{{\"old\":1}}','old','old',now(),now())")
    return {"t":t,"w":w,"j":j,"e":e,"model":model,"keys":keys,"spec":spec,"cfg":cfg,"assets":assets,"root":root}

def spec_write(item):
    sql(f"UPDATE render_executions SET render_spec={js(item['spec'])} WHERE id='{item['e']}'")

def verify_render(item,before,after):
    assert len(before["flows"])==len(after["flows"])==len(before["jobs"])==len(after["jobs"])==1
    assert len(after["render"])==1 and after["render"][0]["id"]==item["e"]
    render=after["render"][0]
    assert render["render_spec"]==before["render"][0]["render_spec"]
    assert render["state"]=="queued" and render["attempt"]==0 and render["progress"]==0
    for key in ("worker_id","fence_token","lease_until","error_message","log_tail","finished_at","heartbeat_at"):
        assert render[key] is None,key
    stamp=datetime.fromisoformat(render["updated_at"])
    assert render["started_at"]==render["updated_at"] and base.FIXTURE_START-timedelta(seconds=5)<=stamp<=datetime.now(timezone.utc)+timedelta(seconds=5)
    assert render["metrics"]==render["output_json"]=={}
    assert after["jobs"][0]["status"]=="awaiting" and after["jobs"][0]["id"]==item["j"]
    assert after["jobs"][0]["attempt_count"]==before["jobs"][0]["attempt_count"]
    assert after["jobs"][0]["external_ticket"]==item["e"]
    assert after["flows"][0]["state"]=="running" and after["task"]["status"]=="rendered"
    assert after["task"]["error_code"] is None and after["task"]["error_message"] is None
    assert after["flows"][0]["request_json"]=={"auto_publish":False,"auto_publish_platforms":[],"keep":17}
    assert len(after["events"])==len(before["events"])+1
    ev=after["events"][-1]
    assert ev["kind"]=="render.p2_requeued" and ev["job_id"]==item["j"] and ev["details"]=={"execution_id":item["e"],"reuse_audio":True}
    assert len(after["objects"])==6
    for a,b in zip(before["objects"],after["objects"]):
        assert {k:v for k,v in a.items() if k!="retain_until"}=={k:v for k,v in b.items() if k!="retain_until"}
        assert a["retain_until"]<b["retain_until"]
        assert datetime.fromisoformat(b["retain_until"])-stamp==timedelta(days=2)
    for key in ("assets","publish","legacy","pins","workdirs","outbox"):assert before[key]==after[key],key

def render_mutation(item,label):
    t,w,j,e=[item[k] for k in ("t","w","j","e")];keys=item["keys"];spec=item["spec"];root=item["root"]
    if label.startswith("changed_"):
        i=int(label.split("_")[1]);(root/keys[i]).write_bytes(b"changed synthetic bytes")
    elif label=="missing_file":(root/keys[0]).unlink()
    elif label=="symlink":
        path=root/keys[0];path.unlink();path.symlink_to(root/keys[5])
    elif label=="wrong_size":
        spec["artifacts"][0]["size_bytes"]+=1;spec_write(item)
    elif label=="foreign_audio":
        spec["request"]["audio_key"]=f"raw/{t}/wrong";spec_write(item)
    elif label=="bad_mode":spec["mode"]="burn_in";spec_write(item)
    elif label=="bad_model":spec["request"]["dubbing_model_job_id"]="invalid";spec_write(item)
    elif label=="missing_ref":sql(f"DELETE FROM storage_object_refs WHERE owner_id='{w}' AND storage_key={lit(keys[4])}")
    elif label=="bad_ref_role":sql(f"UPDATE storage_object_refs SET role='wrong' WHERE owner_id='{w}' AND storage_key={lit(keys[5])}")
    elif label=="wrong_checksum":sql(f"UPDATE storage_objects SET checksum_sha256='{'0'*64}' WHERE storage_key={lit(keys[3])}")
    elif label=="wrong_object_size":sql(f"UPDATE storage_objects SET size_bytes=size_bytes+1 WHERE storage_key={lit(keys[2])}")
    elif label=="deleting":sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key={lit(keys[1])}")
    elif label=="latest_raw":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','raw/{t}/new',now()+interval '1 second')")
    elif label=="latest_srt":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','subtitle_srt','sub/{t}/new',now()+interval '1 second')")
    elif label=="owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'")
    elif label=="ticket":sql(f"UPDATE vr2_jobs SET external_ticket='{uuid4()}' WHERE id='{j}'")
    elif label=="other_flow":sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{t}',2,'failed','dubbing')")
    elif label=="task_code":sql(f"UPDATE tasks SET error_code='other' WHERE id='{t}'")
    elif label=="not_failed":sql(f"UPDATE render_executions SET state='queued' WHERE id='{e}'")
    elif label=="lease":sql(f"UPDATE render_executions SET lease_until=now()+interval '1 hour' WHERE id='{e}'")
    elif label=="uploaded":sql(f"UPDATE render_executions SET uploaded_asset_id='{item['assets'][0]}' WHERE id='{e}'")
    elif label=="publication":sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES(gen_random_uuid(),'{t}','bilibili','unknown')")
    elif label=="active_replay":
        sql(f"UPDATE vr2_workflows SET state='running' WHERE id='{w}'; UPDATE vr2_jobs SET state='awaiting' WHERE id='{j}';"
            f" UPDATE render_executions SET state='uploading',lease_until=now()+interval '1 hour',uploaded_asset_id='{item['assets'][0]}' WHERE id='{e}';"
            f" DELETE FROM storage_object_refs WHERE owner_id='{w}';"
            f" INSERT INTO publish_jobs(id,task_id,platform,state) VALUES(gen_random_uuid(),'{t}','bilibili','unknown')")
    else:raise AssertionError(label)

def post_seed(cfg,mutator=None,*,assets=("video_raw","subtitle_srt")):
    t,old=base.seed(state="published",assets=assets,flows=(("succeeded","publish","succeeded",{}),("failed","dubbing","failed",cfg)))
    p=old[0][1];w,j=old[1]
    receipt={"native_bilibili":True,"confirmed":True,"parts":1,"aid":123,"bvid":"BVfixture"}
    if mutator:mutator(receipt)
    sql(f"UPDATE vr2_jobs SET result={js(receipt)} WHERE id='{p}';"
        f" INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid) VALUES('{p}','{t}','bilibili','published','123','BVfixture')")
    return {"t":t,"w":w,"j":j,"p":p,"cfg":cfg}

def ordinary_seed(cfg,*,quality=None,state="failed",flow_state="failed"):
    t,old=base.seed(assets=("video_raw","subtitle_srt"),flows=((flow_state,"dubbing",state,cfg),))
    w,j=old[0]
    if quality:sql(f"UPDATE vr2_jobs SET result={js({'quality_review':{'status':quality}})} WHERE id='{j}'")
    return {"t":t,"w":w,"j":j,"cfg":cfg}

def retry_pin(runtime,w):
    return runtime/".videoroll-source-pins"/(str(uuid5(NAMESPACE_OID,"VideoRoll-v2-YouDub:"+w))+".json")

def verify_restart(item,before,after,result,expected,status):
    assert result[0]==200 and result[1]["status"]=="pending"
    assert len(after["flows"])==len(before["flows"])+1 and len(after["jobs"])==len(before["jobs"])+1
    assert after["flows"][-1]["request_json"]==expected
    assert after["jobs"][-1]["id"]==result[1]["job_id"]
    assert after["jobs"][-1]["stage"]=="dubbing" and after["jobs"][-1]["runtime_engine"]=="rust-v2"
    assert after["jobs"][-1]["max_attempts"]==5 and after["jobs"][-1]["status"]=="pending"
    assert after["task"]["status"]==status and after["task"]["error_code"] is None
    assert len(after["events"])==len(before["events"])+1
    for key in ("publish","assets","legacy","pins","objects","workdirs","outbox","render"):assert after[key]==before[key],key
    assert all(row["p2_state"] is None for row in after["jobs"])

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    args=p.parse_args();assert __debug__
    identity_vectors()
    bins=[args.rust.resolve(),args.c.resolve()]
    def hashes():
        for binary,digest in zip(bins,(args.rust_sha256,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",digest)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==digest
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b81-dub-retry-",dir="/tmp"))
    owned=identity(root);assert owned[2:4]==(os.geteuid(),os.getegid())
    clean=False;launch_uncertain=False;stop_uncertain=False;instances=[]
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    def stop_all(pg):
        nonlocal stop_uncertain
        failures=[]
        for api in reversed(instances):
            if not api.attempted:
                try:api.stop()
                except BaseException as exc:failures.append(exc)
            if not api.absent:failures.append(RuntimeError("owned API group absence unproved"))
        for api in instances:
            try:api.trace(pg)
            except BaseException as exc:failures.append(exc)
        instances.clear()
        if failures:stop_uncertain=True;raise failures[0]
    try:
        namespace_check(env,args.parent_netns);pg=OwnedPG(root,env);base.fixture=pg
        try:
            pg.init();token=pg.token
            runtime=root/"runtime";runtime.mkdir();(runtime/".videoroll-source-pins").mkdir()
            def launch_pair(echo=False):
                nonlocal launch_uncertain
                paths=[]
                for engine,binary in zip(("rust","c"),bins):
                    path=root/(engine+("-echo" if echo else ""));path.mkdir();paths.append(path)
                    launch_uncertain=True
                    e=dict(env,VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime))
                    if echo:e["VIDEOROLL_V2_DUBBING_BACKEND"]="index-echo"
                    api=OwnedApi(binary,path,pg.db,token,e);instances.append(api)
                    launch_uncertain=False
                    api.wait_ready()
                return [api.instance[2] for api in instances],paths
            ports,paths=launch_pair()
            # Requeue positive, replay and six physical content proof refusals.
            pairs=[]
            for port,path in zip(ports,paths):
                item=render_seed(path);before=physical(item);got=call(port,item,token)
                assert got==(200,{"job_id":item["j"],"status":"awaiting"}),got
                after=physical(item);verify_render(item,before,after);pairs.append(normalized(item,after))
                assert call(port,item,token)==got and physical(item)==after
            assert pairs[0]==pairs[1],"render requeue physical ledger mismatch"
            for label,code,detail in [(f"changed_{i}",409,INVALID) for i in range(6)]+[
                ("wrong_size",409,INVALID),("foreign_audio",409,INVALID),("bad_mode",409,INVALID),
                ("bad_model",409,INVALID),("missing_file",500,"internal server error"),
                ("symlink",400,"invalid input: symbolic link in storage path"),
                ("missing_ref",409,INVALID),("bad_ref_role",409,INVALID),("wrong_checksum",409,INVALID),
                ("wrong_object_size",409,INVALID),("deleting",409,INVALID),("latest_raw",409,INVALID),
                ("latest_srt",409,INVALID),("owner",409,INVALID),("ticket",409,INVALID),("other_flow",409,INVALID),
                ("task_code",409,FAILED),("not_failed",409,FAILED),("lease",409,FAILED),("uploaded",409,FAILED),
                ("publication",409,PUB_BLOCK)]:
                for port,path in zip(ports,paths):
                    item=render_seed(path);render_mutation(item,label);reject(port,item,token,code,detail)
            for port,path in zip(ports,paths):
                item=render_seed(path);render_mutation(item,"active_replay");before=physical(item)
                assert call(port,item,token)==(200,{"job_id":item["j"],"status":"awaiting"})
                assert physical(item)==before
                reject(port,item,token,401,"not authorized",False)
            # Exact existing operation, concurrent cross-runtime retry in same storage root.
            item=render_seed(paths[0])
            # Copy only the six owned synthetic artifacts into the other private root.
            for key in item["keys"]:
                dest=paths[1]/key;dest.parent.mkdir(parents=True,exist_ok=True);dest.write_bytes((paths[0]/key).read_bytes())
            before=physical(item)
            with ThreadPoolExecutor(max_workers=2) as pool:answers=list(pool.map(lambda port:call(port,item,token),ports))
            assert answers==[(200,{"job_id":item["j"],"status":"awaiting"})]*2,answers
            verify_render(item,before,physical(item))
            for port,path in zip(ports,paths):
                item=render_seed(path);before=physical(item)
                sql("CREATE FUNCTION b81_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.kind='render.p2_requeued' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$; CREATE TRIGGER b81_fail BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION b81_fail()")
                try:reject(port,item,token,500,"internal server error")
                finally:sql("DROP TRIGGER b81_fail ON workflow_events; DROP FUNCTION b81_fail()")
                assert physical(item)==before
            print("PASS render retry exact positive physical ledger, all six proofs, ordered failures, replay-before-fences, concurrency and rollback",flush=True)
            # Ordinary provider selection regressions, no model invocation.
            control=runtime/"videoroll-control.json"
            for cfg,pin,control_body,selected in (
                ({},None,None,"voxcpm2"),({"dubbing":{"provider":"moss-tts"}},None,None,"moss-tts"),
                ({"dubbing":{"tts_provider":"moss-tts"}},None,None,"moss-tts"),
                ({"dubbing":{"provider":None,"tts_provider":"moss-tts"}},None,'{"tts_provider":"voxcpm2"}',"voxcpm2"),
                ({"dubbing":{"provider":"unsupported"}},'{"tts_provider":"moss-tts"}',None,"moss-tts"),
                ({},'{"tts_provider":"moss-tts","tts_provider":"voxcpm2"}',None,"voxcpm2"),
                ({},None,'broken control',"voxcpm2"),({},None,'{"tts_provider":"moss-tts"}',"moss-tts")):
                control.unlink(missing_ok=True)
                if control_body:control.write_text(control_body)
                pairs=[]
                for port in ports:
                    item=ordinary_seed(cfg)
                    if pin:retry_pin(runtime,item["w"]).write_text(pin)
                    before=physical(item);answer=call(port,item,token);after=physical(item)
                    expected=dict(cfg,manual_dub_operation_key=None,auto_dub_p2=True,dubbing={"enabled":True,"provider":selected},auto_publish=False,auto_publish_platforms=[])
                    verify_restart(item,before,after,answer,expected,"rendered")
                    assert call(port,item,token)==answer and physical(item)==after
                    pairs.append(normalized(item,after))
                assert pairs[0]==pairs[1]
            control.unlink(missing_ok=True)
            for port in ports:
                item=ordinary_seed({"dubbing":{"provider":"invalid"}})
                reject(port,item,token,409,"conflict: workflow has an unsupported YouDub TTS provider")
                item=ordinary_seed({});retry_pin(runtime,item["w"]).write_text("invalid")
                reject(port,item,token,409,"conflict: YouDub source pin is invalid")
                item=ordinary_seed({},quality="needs_review",state="succeeded")
                before=physical(item);r=call(port,item,token)
                verify_restart(item,before,physical(item),r,{"manual_dub_operation_key":None,"auto_dub_p2":True,
                    "dubbing":{"enabled":True,"provider":"voxcpm2"},"auto_publish":False,"auto_publish_platforms":[]},"rendered")
            print("PASS ordinary provider pins/default/alias/control/serde/quality/replay regression",flush=True)
            # Invalid PostgreSQL Chrono values are a conservative safety hold,
            # not exact HTTP response parity with the original panic/disconnect.
            match={"manual_dub_operation_key":None,"auto_dub_p2":True,
                   "dubbing":{"enabled":True,"provider":"voxcpm2"},"auto_publish":False,"auto_publish_platforms":[]}
            for target in ("task","workflow"):
                for engine,port,path in zip(("rust","c"),ports,paths):
                    item=ordinary_seed(match,flow_state="running")
                    if target=="task":sql(f"UPDATE tasks SET created_at='infinity' WHERE id='{item['t']}'")
                    else:sql(f"UPDATE vr2_workflows SET updated_at='infinity' WHERE id='{item['w']}'")
                    before=physical(item)
                    if engine=="rust":
                        log=path/"api.log";offset=log.stat().st_size
                        try:call(port,item,token)
                        except (http.client.RemoteDisconnected,ConnectionResetError):pass
                        else:raise AssertionError("expected original Chrono disconnect")
                        with log.open("rb") as fd:
                            fd.seek(offset);tail=fd.read(65536)
                        assert b"NaiveDateTime + TimeDelta" in tail and b"overflowed" in tail
                    else:assert call(port,item,token)==(500,{"detail":"internal server error"})
                    assert physical(item)==before and health(port,"/health")[0]==200
            print("PASS two invalid DB Chrono safety holds, original disconnect/C500, both unchanged and healthy",flush=True)
            def post_cases(echo):
                for cfg in ({"post_publish_auto_append":True,"keep":99},{"post_publish_auto_append":False},{"post_publish_auto_append":"true"},{},"old",None):
                    pair=[]
                    for port in ports:
                        item=post_seed(cfg);before=physical(item);r=call(port,item,token);after=physical(item)
                        expected=cfg if not isinstance(cfg,dict) else {"manual_dub_operation_key":None,"auto_dub_p2":True,
                            "dubbing":{"enabled":True},"auto_publish":False,"auto_publish_platforms":[],
                            "post_publish_p2":item["p"],"post_publish_auto_append":cfg.get("post_publish_auto_append") is True}
                        if isinstance(cfg,dict) and echo:expected["parallel_echo"]=True
                        verify_restart(item,before,after,r,expected,"published");pair.append(normalized(item,after))
                        reject(port,item,token,409,P1_BLOCK)
                    assert pair[0]==pair[1],"postpublish restart physical ledger mismatch"
            post_cases(False)
            for field,value in (("confirmed",False),("confirmed","true"),("native_bilibili","true"),("parts","1"),("parts",2),("aid","123"),("bvid","not-BV")):
                for port in ports:
                    item=post_seed({},lambda r:r.update({field:value}));reject(port,item,token,409,P1_INVALID)
            for port in ports:
                item=post_seed({});sql(f"DELETE FROM publish_jobs WHERE id='{item['p']}'");reject(port,item,token,409,P1_INVALID)
                item=post_seed({},assets=("subtitle_srt",));reject(port,item,token,409,"conflict: stage dubbing requires an existing V2 video_raw asset")
                item=post_seed({},assets=("video_raw",));reject(port,item,token,409,"conflict: requested stage needs a translated SRT")
                for state in ("running","paused","unknown"):
                    item=post_seed({});sql(f"UPDATE vr2_workflows SET state='{state}' WHERE id='{item['w']}'");reject(port,item,token,409,P1_BLOCK)
                item=post_seed({});sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES(gen_random_uuid(),'{item['t']}','bilibili','draft')");reject(port,item,token,409,P1_BLOCK)
                item=post_seed({});t=item["t"];w,p=str(uuid4()),str(uuid4())
                sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',3,'succeeded','publish');"
                    f" INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,result) VALUES('{p}','{t}','{w}',3,'publish','fixture:{p}','succeeded',(SELECT result FROM vr2_jobs WHERE id='{item['p']}'));"
                    f" INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid) VALUES('{p}','{t}','bilibili','published','123','BVfixture')")
                reject(port,item,token,409,P1_INVALID)
                item=post_seed({});t=item["t"];w,p=str(uuid4()),str(uuid4())
                sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',3,'failed','publish');"
                    f" INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state) VALUES('{p}','{t}','{w}',3,'publish','fixture:{p}','pending')")
                reject(port,item,token,409,P1_BLOCK)
                item=post_seed({});sql(f"UPDATE operation_inbox SET p2_state='queued',p2_dubbing_job_id='{item['j']}',p2_aid=123,p2_output_video_key='synthetic',p2_title='fixture',p2_attempt=1,p2_created_at=now() WHERE id='{item['p']}'");reject(port,item,token,409,P1_BLOCK)
                item=post_seed({});sql(f"INSERT INTO operation_inbox(id,task_id,runtime_engine,stage,status,operation_key,max_attempts,attempt_count,sau_platform,sau_account_id,sau_video_key,sau_fingerprint) VALUES(gen_random_uuid(),'{item['t']}','rust-v2','sau_publish','queued','fixture:{uuid4()}',1,1,'douyin','{uuid4()}','synthetic','fixture')");reject(port,item,token,409,P1_BLOCK)
                item=post_seed({});sql("CREATE FUNCTION b81_no_job() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.stage='dubbing' AND NEW.runtime_engine='rust-v2' THEN RETURN NULL; END IF; RETURN NEW; END$$; CREATE TRIGGER b81_no_job BEFORE INSERT ON operation_inbox FOR EACH ROW EXECUTE FUNCTION b81_no_job()")
                try:
                    before=physical(item);assert call(port,item,token)==(502,{"detail":"upstream temporarily unavailable"})
                    after=physical(item);assert len(after["flows"])==len(before["flows"])+1 and after["jobs"]==before["jobs"]
                    assert len(after["events"])==len(before["events"])+1 and after["task"]["status"]=="published"
                finally:sql("DROP TRIGGER b81_no_job ON operation_inbox; DROP FUNCTION b81_no_job()")
            stop_all(pg);ports,paths=launch_pair(True);post_cases(True)
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS postpublication exact typed single P1, failed/missing fences, append/social/active blockers, true/false/nonobject auto_append and echo, committed missing receipt; no Worker or dispatch",flush=True)
        finally:
            failures=[]
            try:stop_all(pg)
            except BaseException as exc:failures.append(exc)
            try:
                pg.close()
                assert pg.inspect() is None
            except BaseException as exc:failures.append(exc)
            try:hashes()
            except BaseException as exc:failures.append(exc)
            if failures:raise failures[0]
            assert not launch_uncertain and not stop_uncertain;clean=True
    finally:
        if clean and identity(root)==owned:
            shutil.rmtree(root);assert not root.exists();print("B81_PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD fixture root retained",root,flush=True)

if __name__=="__main__":main()
