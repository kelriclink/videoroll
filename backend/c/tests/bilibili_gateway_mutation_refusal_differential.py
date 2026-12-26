"""Actual denied Bili browser POST/PUT only; no allowed mutator/platform call."""
import argparse
import pathlib
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f
import bilibili_settings_differential as b
from subtitle_gateway_mutation_refusal_differential import request

def main():
    p=argparse.ArgumentParser();p.add_argument("--baseline",action="store_true")
    p.add_argument("--require-zero-put-fidelity",action="store_true")
    opts=p.parse_args();instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-bili-mutation-refusal-") as tmp:
            root=pathlib.Path(tmp)
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service))
            uid=str(uuid4())
            cases={
                "POST":["/bilibili/private","/bilibili/publish/settings","/bilibili/auth/settings",
                        "/bilibili/auth/me","/bilibili/archive/types","/bilibili/discovery",
                        "/bilibili/publish/jobs/"+uid,"/bilibili/accounts/"+uid,
                        "/bilibili/subtitles/"+uid],
                "PUT":["/bilibili/private","/bilibili/publish","/bilibili/accounts",
                       "/bilibili/archive/type/recommend","/bilibili/auth/me",
                       "/bilibili/discovery","/bilibili/publish/jobs/"+uid,
                       "/bilibili/accounts/"+uid+"/check"]
            }
            # Every normalized alias remains unknown. Do not send
            # encoded paths that could normalize to an allowed mutator.
            for paths in cases.values():
                paths.extend(["/bilibili/%70rivate","/bilibili/./private","/bilibili//private",
                              "/bilibili/private%2F..%2Fprivate","/bilibili/private%3Ftail",
                              "/bilibili/private%23tail","/bilibili/private?real=query"])
            def snapshot():
                return f.sql("SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a), 'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j),'accounts',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM accounts a))::text")
            before=snapshot()
            def pair(method,path,service,auth,ctype,body):
                first=2 if service else 0
                good={"x-videoroll-internal-token":b.HMAC} if service else {"x-videoroll-v2-internal-token":f.TOKEN}
                wrong={"x-videoroll-v2-internal-token":f.TOKEN} if service else {"x-videoroll-internal-token":b.HMAC}
                h=dict(good if auth=="good" else wrong if auth=="wrong-role" else {})
                if ctype:h["Content-Type"]=ctype
                prefix="" if service else "/api/v1"
                return [request(instances[i][2],method,prefix+path,h,body) for i in (first,first+1)]
            expected=(404,{"detail":"bilibili browser operation not found"})
            changed=0;misrouted_read=0;count=0
            variants=[(None,None),("application/json",b"{"),("text/plain",b'{"not":"used"}'),(None,b"broken")]
            for method,paths in cases.items():
                for path in paths:
                    for ctype,body in variants:
                        if method=="PUT" and body is None and not opts.require_zero_put_fidelity:continue
                        a,c=pair(method,path,False,"good",ctype,body)
                        assert a==expected,(method,path,ctype,body,a)
                        if opts.baseline:
                            if c==(501,{"detail":"C handler is not migrated yet"}):changed+=1
                            elif method=="POST" and path in ("/bilibili/publish/settings","/bilibili/auth/settings") and c[0]==200:misrouted_read+=1
                            else:assert c==a,(method,path,a,c)
                        else:assert a==c,(method,path,ctype,body,a,c)
                        count+=1
                    for auth in ("absent","wrong-role"):
                        a,c=pair(method,path,False,auth,"application/json",b"{")
                        assert a==c==(401,{"detail":"not authorized"}),(method,path,auth,a,c)
                    a,c=pair(method,path,True,"good","application/json",b"{")
                    assert a==c==(404,{"detail":"Not Found"}),(method,path,a,c)
            if opts.baseline:assert changed;print("BASELINE C501 instead of Rust404 cases",changed,"misrouted settings C200",misrouted_read,flush=True)
            # Refusal-only DELETE fallback is not a business route. No
            # allowed /accounts/{id} DELETE (including malformed UUIDs) is
            # sent; those nonempty identities remain held in the C policy.
            delete_count=0
            for path in ("/bilibili/private","/bilibili/publish/settings","/bilibili/accounts/"+uid+"/check"):
                for ctype,body in variants:
                    a,c=pair("DELETE",path,False,"good",ctype,body)
                    if opts.baseline:assert a==expected and c[0]==404,(path,a,c)
                    else:assert a==c==expected,(path,a,c)
                    delete_count+=1
                for auth in ("absent","wrong-role"):
                    a,c=pair("DELETE",path,False,auth,None,None)
                    if opts.baseline:assert a==(401,{"detail":"not authorized"}) and c[0] in (401,404),(path,a,c)
                    else:assert a==c==(401,{"detail":"not authorized"}),(path,a,c)
                for auth,answer in (("good",(404,{"detail":"Not Found"})),
                    ("absent",(401,{"detail":"internal service credentials required"})),
                    ("wrong-role",(401,{"detail":"internal service credentials required"}))):
                    a,c=pair("DELETE",path,True,auth,None,None)
                    assert a==c==answer,(path,auth,a,c)
            assert before==snapshot()
            print("PASS",count,"authorized POST/PUT refusal cases,",delete_count,"authorized refusal-only DELETE cases plus auth and standalone guards, DB unchanged; raw path/PUT CL0 blockers remain",flush=True)
    finally:
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
