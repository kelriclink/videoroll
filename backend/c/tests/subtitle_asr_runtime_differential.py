#!/usr/bin/env python3
"""Browser-only read extensions; synthetic status-only ASR broker, no real GPU."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import pathlib
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_task_queue_asr_differential import Mock
import subtitle_queue_async as async_test
async_test.write.gate="false"
PATH="/subtitle/asr/runtime"
SETTINGS="/subtitle/task_queue/settings"
CUDA={"available":True,"resident":False,"loaded":False}
OFFLINE={"state":"offline","transport":"unix-framed-json","backends":[]}
def seed():
    expected={}
    for case in ("valid","null-assignment","typed","different-stage","legacy-owner","expired","pending","generation","flow-failed","other-stage","no-key","no-lease"):
        tid,wid,jid=[str(uuid4()) for _ in range(3)]
        stage="download" if case=="other-stage" else "subtitle"
        current="render" if case=="different-stage" else stage
        owner="python" if case=="legacy-owner" else "rust"
        flow="failed" if case=="flow-failed" else "running"
        state="pending" if case=="pending" else "running"
        gen=2 if case=="generation" else 1
        lease="NULL" if case=="no-lease" else "clock_timestamp()-interval '1 day'" if case=="expired" else "clock_timestamp()+interval '1 day'"
        assign={"engine":"cuda-whisper","reason":"fixture reason","mode":"auto"}
        if case=="null-assignment":assign=None
        elif case=="typed":assign={"engine":42,"reason":True,"mode":{"x":1}}
        data={} if case=="no-key" else {"asr_assignment":assign}
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{tid}','local','own','created','{owner}');
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{wid}','{tid}',1,'{flow}','{current}');
          INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,lease_until,available_at,result)
          VALUES('{jid}','{wid}','{tid}','{stage}',{gen},'fixture:{jid}','{state}',{lease},now(),{f.literal(json.dumps(data))}::jsonb)""")
        if case in ("valid","null-assignment","typed","different-stage","legacy-owner"):
            values=assign if assign is not None else {k:None for k in ("engine","reason","mode")}
            if case=="typed":values={"engine":"42","reason":"true","mode":'{"x": 1}'}
            expected[tid]={"task_id":tid,**values}
    return expected
def snapshot():
    return f.sql("SELECT jsonb_build_object('tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM vr2_jobs j),'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s))")
def no_duplicates(pairs):
    obj={}
    for key,value in pairs:
        assert key not in obj,"duplicate response key"
        obj[key]=value
    return obj
def request(port,path,headers):
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{path}",headers=headers),timeout=10)
    except HTTPError as e:r=e
    with r:return r.status,json.loads(r.read(),object_pairs_hook=no_duplicates),r.headers.get("Allow"),r.headers.get("Content-Type")
def normalize(data):
    value=dict(data);value["assignments"]=sorted(value["assignments"],key=lambda x:x["task_id"]);return value
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--baseline",action="store_true");args=parser.parse_args()
    instances=[]
    try:
        db=f.initialize();expected=seed();before=snapshot()
        with tempfile.TemporaryDirectory(prefix="vr-asr-runtime-") as tmp:
            root=pathlib.Path(tmp);mock=Mock(root)
            try:
                for binary in (f.RUST,f.C):instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
                def pair(path=PATH,headers=read.API):
                    return [request(instances[i][2],"/api/v1"+path,headers) for i in (0,2)]
                cases=[("offline","good",b'{"ok":false}',OFFLINE),
                       ("missing result","good",b'{"ok":true}',{}),
                       ("null result","good",b'{"ok":true,"result":null}',{}),
                       ("normal","good",b'{"ok":true,"result":{"state":"online","transport":"unix-framed-json","backends":[{"engine":"openvino","running":2}],"nested":{"x":1},"assignments":"override","cuda_runtime":"override"}}',
                        {"state":"online","transport":"unix-framed-json","backends":[{"engine":"openvino","running":2}],"nested":{"x":1}}),
                       ("duplicate","fragment",br'{"ok":false,"ok":true,"result":{"x":1,"\u0078":{"a":1,"a":2},"\u0000k":1,"\u0000k":2,"z":18446744073709551615}}',
                        {"x":{"a":2},"\0k":2,"z":18446744073709551615}),
                       ("bad JSON","good",b'{"ok":true',OFFLINE),
                       ("zero","zero",b"",OFFLINE),("oversize","oversize",b"",OFFLINE),("truncated","short",b"",OFFLINE),
                       ("timeout","timeout",b"",OFFLINE)]
                for name,mode,payload,base in cases:
                    mock.mode=mode;mock.payload=payload
                    n=len(mock.requests);a,b=pair()
                    assert a[0]==200 and a[1]["cuda_runtime"]==CUDA,(name,a)
                    assert {r["task_id"]:r for r in a[1]["assignments"]}==expected
                    assert {k:v for k,v in a[1].items() if k not in ("assignments","cuda_runtime")}==base
                    if args.baseline:
                        assert b[0]==501 and len(mock.requests)==n+1,(name,b)
                    else:
                        assert b[0]==200 and normalize(a[1])==normalize(b[1]) and a[2:]==b[2:] and len(mock.requests)==n+2,(name,a,b)
                    print("PASS",name,"baseline" if args.baseline else "paired",flush=True)
                n=len(mock.requests)
                for headers in ({},{"x-videoroll-v2-internal-token":"bad"}):
                    a,b=pair(headers=headers);assert a==b and a[0]==401
                    a,b=pair(SETTINGS,headers);assert a==b and a[0]==401
                for path in (PATH,SETTINGS):
                    for headers,code in ((read.HEADER,404),({},401),({"x-videoroll-internal-token":"bad"},403)):
                        a,b=[request(instances[i][2],path,headers) for i in (1,3)]
                        if args.baseline and path==SETTINGS:
                            print("BASELINE standalone GET settings",a,b,flush=True)
                            assert a[:2]==b[:2] and a[0]==code
                        else:assert a==b and a[0]==code,(a,b)
                for suffix in ("","?limit=bad"):
                    a,b=pair(SETTINGS+suffix);assert a[:3]==(405,{"detail":"Method Not Allowed"},"PUT"),a
                    assert b[0]==501 if args.baseline else a==b,(a,b)
                assert len(mock.requests)==n and before==snapshot()
                if not args.baseline:
                    mock.mode="timeout"
                    start=time.monotonic()
                    with ThreadPoolExecutor(1) as pool:
                        pending=pool.submit(request,instances[2][2],"/api/v1"+PATH,read.API)
                        time.sleep(.15);h=time.monotonic()
                        assert read.call(instances[2][2],"/health",{})[0]==200 and time.monotonic()-h<1.5
                        assert pending.result(timeout=5)[0]==200
                    assert time.monotonic()-start<4
                    mock.mode="good";mock.payload=b'{"ok":true,"result":{"a":1}}'
                    a,b=pair();assert normalize(a[1])==normalize(b[1])
                    # Entire broker value stays duplicate-last and bounded.
                    # Envelope depth is 2 containers; Rust permits 127 total.
                    for n in (125,126,6000):
                        mock.payload=b'{"ok":true,"result":{"nested":'+b"["*n+b"7"+b"]"*n+b"}}"
                        a,b=pair();assert a[0]==b[0]==200 and normalize(a[1])==normalize(b[1]),n
                        assert ("nested" in a[1])==(n==125)
                    for n in (126,127,6000):
                        mock.payload=b'{"ignored":'+b"["*n+b"7"+b"]"*n+b',"ok":true,"result":{"keep":true}}'
                        a,b=pair();assert a[0]==b[0]==200 and normalize(a[1])==normalize(b[1]),n
                        assert ("keep" in a[1])==(n==126)
                    # A successful but non-object result is unsafe for Rust
                    # string indexing. C rejects rather than panic. Large
                    # broker payload is valid framed input but not returned
                    # above the existing 4MiB HTTP response budget.
                    for payload in (b'{"ok":true,"result":[]}',b'{"ok":true,"result":"bad"}',
                                    b'{"ok":true,"result":{"huge":"'+b"x"*4300000+b'"}}'):
                        mock.payload=payload
                        assert request(instances[2][2],"/api/v1"+PATH,read.API)[:2]==(500,{"detail":"internal server error"})
                    mock.payload=b'{"ok":true,"result":{"a":1}}'
                    a,b=pair(PATH+"?ignored=yes");assert normalize(a[1])==normalize(b[1])
                    # Previous successful, malformed, and timed-out socket
                    # exchanges never invoke inference or mutate assignments.
                    assert not mock.errors,mock.errors
                    assert before==snapshot()
                    mock.close()
                    a,b=pair();assert normalize(a[1])==normalize(b[1]) and a[1]["state"]=="offline"
                print("PASS native ASR runtime and GET405 browser extensions, no DB changes")
            finally:mock.close()
    finally:
        for x in reversed(instances):f.stop(x)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
