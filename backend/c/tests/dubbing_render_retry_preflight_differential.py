#!/usr/bin/env python3
"""Original render-only retry structural rejection before first file proof.
No renderer, dubbing model, file access or new durable state.
"""
import argparse
import copy
from http.client import RemoteDisconnected
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace,assert_trace,state
from dubbing_retry_admission_differential import call

INVALID=(409,{"detail":"conflict: P2 retry requires intact original audio handoff evidence"})
HELD=(409,{"detail":"conflict: P2 render-only retry requires original audio handoff verification"})
INTERNAL=(500,{"detail":"internal server error"})
SENTINEL="do-not-open-render-proof-fixture"

def start_traced(binary,root,db,label):
    with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    trace=root/(label+".trace");log=(root/(label+".log")).open("wb")
    runtime=root/"runtime";runtime.mkdir(exist_ok=True)
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime))
    proc=subprocess.Popen(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect,openat,openat2,newfstatat,statx,readlinkat","-o",str(trace),str(binary),"api"],env=env,stdout=log,stderr=log,start_new_session=True)
    inst=(proc,log,port,trace)
    for _ in range(120):
        if proc.poll() is not None:break
        try:
            if f.request(port,"/health")[0]==200:return inst
        except OSError:pass
        time.sleep(.1)
    stop_trace(inst);raise RuntimeError("isolated traced API startup failed: "+label)

def seed(change=None,*,raw=None):
    t,w,j,e,m=map(str,(uuid4(),uuid4(),uuid4(),uuid4(),uuid4()))
    t="a"+t[1:] # guarantee the uppercase task identity differs
    spec={"mode":"dub_burn_in","task_id":t,"render_job_id":j,
          "request":{"dubbing_model_job_id":m,"input_key":f"raw/{t}/{SENTINEL}"},
          "artifacts":[{"role":role,"storage_key":f"raw/{t}/{SENTINEL}","sha256":"0"*64,"size_bytes":1} for role in ("input","audio","ass","srt")]}
    if change is not None:spec=change(copy.deepcopy(spec))
    text=raw if raw is not None else json.dumps(spec)
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','rendered','rust');
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',1,'failed','dubbing');
      INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine)
        VALUES('{j}','fixture:{j}','failed','{{}}','{w}','{t}','dubbing',1,5,5,'rust-v2');
      INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,mode,render_spec)
        VALUES('{e}','{j}','{t}','{w}','failed','dub_burn_in',{f.literal(text)}::jsonb)""")
    return t,w,j,e,m

def snapshot(item):
    t,w,j,e,m=item
    result=state(t)
    result["render"]=json.loads(f.sql(f"SELECT to_jsonb(r) FROM render_executions r WHERE id='{e}'"))
    result["refs"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(r) ORDER BY storage_key,role),'[]') FROM storage_object_refs r WHERE owner_id IN ('{t}','{w}')"))
    return result

def update(k,v):
    def change(s):s[k]=v;return s
    return change
def model(s,value):
    s["request"]["dubbing_model_job_id"]=value
    return s

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-dub-render-preflight-") as tmp:
        root=Path(tmp);paired=held=0
        try:
            db=init(root);rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            def pair(item,expect,*,decode_failure=False):
                nonlocal paired
                before=snapshot(item);t,_,j,_,_=item
                log=root/"rust.log";prior=log.read_text(errors="replace").count("panicked at")
                try:x=call(rust[2],t,j)
                except (RemoteDisconnected,ConnectionResetError):
                    assert decode_failure
                    for _ in range(30):
                        if log.read_text(errors="replace").count("panicked at")>prior:break
                        time.sleep(.1)
                    else:raise AssertionError("no fresh chrono decode panic")
                    x=INTERNAL
                y=call(c[2],t,j)
                assert x==y==expect,(t,x,y,expect)
                assert snapshot(item)==before,t
                assert f.request(rust[2],"/health")[0]==f.request(c[2],"/health")[0]==200
                paired+=1
            def hold(item):
                nonlocal held
                before=snapshot(item);t,_,j,_,_=item
                assert call(c[2],t,j)==HELD,t
                assert snapshot(item)==before,t;held+=1
            for change in (lambda s:None,lambda s:[],lambda s:{},update("mode","burn_in"),update("mode",None),
                update("task_id",str(uuid4())),update("task_id",12),update("render_job_id",str(uuid4())),
                lambda s:update("task_id",s["task_id"].upper())(s),lambda s:update("render_job_id",s["render_job_id"].replace("-",""))(s),
                update("request",None),update("request",{}),lambda s:model(s,None),lambda s:model(s,42),lambda s:model(s,"not-uuid"),
                lambda s:model(s,"x"*36),lambda s:model(s,"urn:uuid:"+"x"*36),lambda s:model(s,"0"*33),
                update("artifacts",None),update("artifacts",{}),update("artifacts",[{}]*3),update("artifacts",[{}]*5),
                lambda s:{k:v for k,v in s.items() if k!="artifacts"}):
                pair(seed(change),INVALID)
            # Full Value decode failure precedes even invalid identity.
            for raw in ('{"opaque":1e309}', '{"opaque":'+'['*127+'0'+']'*127+'}'):
                pair(seed(raw=raw),INTERNAL)
            # V1Task decode precedes spec qualification. Both timestamp
            # columns are typed but never serialized in this refusal path.
            for stamp in ("infinity","-infinity","294000-01-01 00:00:00+00"):
                for col in ("created_at","updated_at"):
                    item=seed(raw='{"opaque":1.5e308}')
                    f.sql(f"UPDATE tasks SET {col}={f.literal(stamp)} WHERE id='{item[0]}'")
                    pair(item,INTERNAL,decode_failure=True)
            for stamp in ("0001-01-01 00:00:00 BC","262142-12-31 23:59:59.999999+00"):
                item=seed(raw='{}')
                f.sql(f"UPDATE tasks SET created_at={f.literal(stamp)},updated_at={f.literal(stamp)} WHERE id='{item[0]}'")
                pair(item,INVALID)
            # Accepted model UUID spellings now proceed to proof validation.
            # Remove input_key deliberately so no sentinel path can be opened.
            def missing_input(s,conv):
                model(s,conv(s["request"]["dubbing_model_job_id"]))
                s["request"].pop("input_key")
                return s
            for conv in (lambda x:x,lambda x:x.upper(),lambda x:x.replace("-",""),lambda x:"{"+x+"}",lambda x:"urn:uuid:"+x,lambda x:"URN:UUID:"+x):
                pair(seed(lambda s:missing_input(s,conv)),INVALID)
            hold(seed(raw='{"opaque":1.5e308}'))
            item=seed();f.sql(f"UPDATE render_executions SET render_spec=jsonb_set(render_spec,'{{opaque}}',to_jsonb(repeat('x',2100000))) WHERE id='{item[3]}'");hold(item)
            print("PASS",paired,"exact original render-only preflight refusals; retained",held,"conservative no-effect holds",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3]);assert SENTINEL not in c[3].read_text(errors="replace")
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3]);assert SENTINEL not in rust[3].read_text(errors="replace")
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
