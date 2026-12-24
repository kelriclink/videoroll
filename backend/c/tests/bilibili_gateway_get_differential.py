"""Actual Rust/C browser wildcard refusal; only local isolated DB reads."""
import argparse
import pathlib
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f
import bilibili_settings_differential as b

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--baseline",action="store_true")
    parser.add_argument("--require-raw-path-fidelity",action="store_true")
    args=parser.parse_args()
    db=f.initialize();instances=[]
    try:
        with tempfile.TemporaryDirectory(prefix="vr-bili-gateway-") as tmp:
            root=pathlib.Path(tmp)
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service))
            task,job=str(uuid4()),str(uuid4())
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','created','rust'); INSERT INTO publish_jobs(id,task_id,platform,state,meta_json,created_at,updated_at) VALUES('{job}','{task}','bilibili','draft','{{}}','2026-01-02T00:00:00Z','2026-01-02T01:02:03.123456Z')")
            b.seed({"default_meta":{"title":"fixture, no real platform data"},"upload_workers":3})
            def snapshot():
                return f.sql("SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a),'jobs',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p),'accounts',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM accounts a))::text")
            before=snapshot()
            def pair(path,service=False,auth=True,hmac=True):
                first=2 if service else 0
                token=b.HMAC if service else f.TOKEN
                if not hmac:token=f.TOKEN if service else b.HMAC
                if not auth:token=None
                return [b.req(instances[i][2],path=path,token=token,service=service) for i in (first,first+1)]
            denied=["/bilibili/private","/bilibili/archive","/bilibili/archive/type/recommend",
                    "/bilibili/publish","/bilibili/publish/jobs/"+job+"/extra",
                    "/bilibili/accounts/"+job,"/bilibili/accounts/"+job+"/check",
                    "/bilibili/subtitles","/bilibili/subtitles/"+job,
                    "/bilibili/auth/settings/extra","/bilibili/publish/settings/",
                    "/bilibili/not%3Freal","/bilibili/not%23real","/bilibili/not%25real",
                    "/bilibili/private?real=query"]
            refusal=(404,{"detail":"bilibili browser operation not found"})
            changed=0
            for path in denied:
                r,c=pair(path)
                assert r==refusal,(path,r)
                if args.baseline:
                    if c==(501,{"detail":"C handler is not migrated yet"}):changed+=1
                    else:assert c==r,(path,r,c)
                else:assert c==r,(path,r,c)
                for auth,hmac in ((False,True),(True,False)):
                    r,c=pair(path,auth=auth,hmac=hmac)
                    assert r==c and r[0]==401,(path,r,c)
                # Standalone uses its independent HMAC route allow-list.
                r,c=pair(path,service=True)
                assert r==c==(404,{"detail":"Not Found"}),(path,r,c)
            if args.baseline:assert changed;print("BASELINE denied wildcard returns 501",changed,flush=True)
            concrete=["/bilibili/publish/settings","/bilibili/publish/settings?fixture=1",
                      "/bilibili/auth/settings","/bilibili/publish/jobs/"+job,
                      "/bilibili/publish/jobs/"+str(uuid4())]
            for path in concrete:
                for service in (False,True):
                    r,c=pair(path,service)
                    assert r==c and r[0] in (200,404),(path,r,c)
                    for auth,hmac in ((False,True),(True,False)):
                        r,c=pair(path,service,auth,hmac)
                        assert r==c and r[0] in (401,403),(path,r,c)
            # Native extension is implemented on the existing orchestrator wildcard;
            # it remains outside the standalone publisher service allow-list.
            r,c=pair("/bilibili/accounts")
            assert r==(200,{"accounts":[]}) and (c==r or (args.baseline and c==(501,{"detail":"C handler is not migrated yet"}))), (r,c)
            assert pair("/bilibili/accounts",True)==[(404,{"detail":"Not Found"})]*2
            # Known LWS pre-handler raw alias normalization: exact route may
            # receive a decoded static segment or collapsed dot/slash. No
            # transport reconstruction assumed. Test local settings only.
            aliases=["/bilibili/publish/%73ettings","/bilibili/publish/./settings",
                     "/bilibili/publish//settings","/bilibili/publish%2F..%2Fpublish/settings"]
            mismatches=[]
            for path in aliases:
                for service in (False,True):
                    r,c=pair(path,service)
                    if r!=c:
                        assert r[0]==404 and c[0]==200,(path,r,c)
                        mismatches.append((path,service))
            assert before==snapshot()
            print("PASS browser refusal/auth and concrete routes, standalone allow-list, unchanged DB; known raw aliases",mismatches,flush=True)
            if args.require_raw_path_fidelity:assert not mismatches,mismatches
    finally:
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
