"""Actual denied subtitle browser mutations only; no allowed mutation called."""
import argparse
import http.client
import json
import pathlib
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f
import subtitle_dictionary_differential as read

def request(port,method,path,headers,body):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=10)
    try:
        conn.request(method,path,body=body,headers=headers)
        r=conn.getresponse();raw=r.read()
        try:value=json.loads(raw)
        except ValueError:value=raw.decode("utf-8","replace")
        return r.status,value
    finally:conn.close()

def main():
    p=argparse.ArgumentParser();p.add_argument("--baseline",action="store_true")
    p.add_argument("--require-zero-put-fidelity",action="store_true")
    opts=p.parse_args();instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-mutation-refusal-") as tmp:
            root=pathlib.Path(tmp)
            for service in (False,True):
                for binary in (f.RUST,f.C):
                    home=root/(("rust" if binary==f.RUST else "c")+("-service" if service else "-api"))
                    home.mkdir()
                    instances.append(read.service(binary,home,db) if service else f.start(binary,home,db))
            uid=str(uuid4())
            cases={
                "POST":["/subtitle/private","/subtitle/settings","/subtitle/task_queue/pause",
                        "/subtitle/asr/settings","/subtitle/hardware/intel","/subtitle/agents/videos",
                        "/subtitle/embedding/runtime","/subtitle/translate/model-providers/"+uid],
                "PUT":["/subtitle/private","/subtitle/jobs","/subtitle/hardware/intel",
                       "/subtitle/embedding/models/download","/subtitle/dictionaries/import",
                       "/subtitle/agents/runs/"+uid,"/subtitle/task_queue/broker"],
                "DELETE":["/subtitle/private","/subtitle/task_queue/pause","/subtitle/asr/settings",
                          "/subtitle/agents/videos","/subtitle/embedding/runtime","/subtitle/translate/settings",
                          "/subtitle/knowledge/import","/subtitle/translate/model-providers/"+uid+"/remote-models"]
            }
            # Every normalized alias remains an unknown operation. Do NOT
            # test encoded separators aimed at an allowed mutator here.
            for paths in cases.values():
                paths.extend(["/subtitle/%70rivate","/subtitle/./private","/subtitle//private",
                              "/subtitle/private%2F..%2Fprivate","/subtitle/private%3Ftail",
                              "/subtitle/private%23tail","/subtitle/private?real=query"])
            def snapshot():
                return f.sql("SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a), 'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM subtitle_jobs j),'runs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM translation_agent_runs r))::text")
            before=snapshot()
            def pair(method,path,service,auth,ctype,body):
                first=2 if service else 0
                h=dict((read.HEADER if service else read.API) if auth=="good" else
                       (read.API if service else read.HEADER) if auth=="wrong-role" else {})
                if ctype:h["Content-Type"]=ctype
                prefix="" if service else "/api/v1"
                results=[]
                for i in (first,first+1):
                    try:results.append(request(instances[i][2],method,prefix+path,h,body))
                    except Exception as e:raise AssertionError((i,method,path,service,auth,ctype,body,type(e).__name__)) from e
                return results
            expected=(404,{"detail":"subtitle browser operation not found"})
            changed=0
            variants=[(None,None),("application/json",b"{"),("text/plain",b'{"not":"used"}'),(None,b"broken")]
            count=0
            for method,paths in cases.items():
                for path in paths:
                    for ctype,body in variants:
                        if method=="PUT" and body is None and not opts.require_zero_put_fidelity:continue # known CL=0 transport timeout
                        a,b=pair(method,path,False,"good",ctype,body)
                        assert a==expected,(method,path,ctype,body,a)
                        if opts.baseline:
                            if b==(501,{"detail":"C handler is not migrated yet"}):changed+=1
                            else:assert b==a,(method,path,a,b)
                        else:assert a==b,(method,path,ctype,body,a,b)
                        count+=1
                    for auth in ("absent","wrong-role"):
                        a,b=pair(method,path,False,auth,"application/json",b"{")
                        assert a==b==(401,{"detail":"not authorized"}),(method,path,auth,a,b)
                    a,b=pair(method,path,True,"good","application/json",b"{")
                    assert a==b==(404,{"detail":"Not Found"}),(method,path,a,b)
            if opts.baseline:
                assert changed;print("BASELINE C501 instead of Rust404 cases",changed,flush=True)
            assert before==snapshot()
            print("PASS",count,"authorized refusal payload/MIME cases plus auth and standalone guards, unchanged DB; no allowed mutation called; PUT CL=0 timeout remains known blocker",flush=True)
    finally:
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
