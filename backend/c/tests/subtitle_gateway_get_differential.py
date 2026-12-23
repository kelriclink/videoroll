"""Actual original V1 browser GET refusal, local synthetic DB only."""
import argparse
import pathlib
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f
import subtitle_dictionary_differential as read

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--baseline",action="store_true")
    parser.add_argument("--require-raw-path-fidelity",action="store_true")
    args=parser.parse_args();instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-gateway-") as tmp:
            root=pathlib.Path(tmp)
            for service in (False,True):
                for binary in (f.RUST,f.C):
                    home=root/(("rust" if binary==f.RUST else "c")+("-service" if service else "-api"))
                    home.mkdir()
                    instances.append(read.service(binary,home,db) if service else f.start(binary,home,db))
            def pair(path,service=False,auth=True,correct=True):
                first=2 if service else 0;prefix="" if service else "/api/v1"
                h=(read.HEADER if service else read.API) if correct else (read.API if service else read.HEADER)
                if not auth:h={}
                return [read.call(instances[i][2],prefix+path,h) for i in (first,first+1)]
            def snapshot():
                return f.sql("SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM subtitle_jobs j),'runs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM translation_agent_runs r))::text")
            before=snapshot();uid=str(uuid4())
            denied=["/subtitle/private","/subtitle/task_queue/pause","/subtitle/task_queue/pause/extra",
                    "/subtitle/asr/external/test","/subtitle/asr/groq/test","/subtitle/asr/cloudflare/test",
                    "/subtitle/models/download","/subtitle/models/upload","/subtitle/models/proxy/test",
                    "/subtitle/embedding/models/download","/subtitle/embedding/test",
                    "/subtitle/knowledge/import","/subtitle/knowledge/rebuild-embeddings",
                    "/subtitle/dictionaries/import","/subtitle/dictionaries/lookup","/subtitle/dictionaries/promote",
                    "/subtitle/agents/videos/"+uid,"/subtitle/agents/runs/"+uid+"/extra",
                    "/subtitle/tasks/"+uid+"/unknown","/subtitle/translate/test",
                    "/subtitle/translate/model-providers/abc","/subtitle/translate/settings/",
                    "/subtitle/private%3Ftail","/subtitle/private%23tail","/subtitle/private%25tail",
                    "/subtitle/private?real=query"]
            refusal=(404,{"detail":"subtitle browser operation not found"})
            changed=0
            for path in denied:
                a,b=pair(path);assert a==refusal,(path,a)
                if args.baseline:
                    if b==(501,{"detail":"C handler is not migrated yet"}):changed+=1
                    else:assert b==a,(path,a,b)
                else:assert a==b,(path,a,b)
                for auth,correct in ((False,True),(True,False)):
                    a,b=pair(path,auth=auth,correct=correct)
                    assert a==b and a[0]==401,(path,a,b)
                a,b=pair(path,True)
                assert a==b==(404,{"detail":"Not Found"}),(path,a,b)
            if args.baseline:assert changed;print("BASELINE denied wildcard returns 501",changed,flush=True)
            concrete=["/subtitle/translate/settings","/subtitle/translate/settings?fixture=1",
                      "/subtitle/translate/model-providers","/subtitle/dictionaries/sources",
                      "/subtitle/knowledge/items","/subtitle/agents/runs",
                      "/subtitle/task_queue","/subtitle/agents/runs/not-a-uuid"]
            for path in concrete:
                for service in (False,True):
                    a,b=pair(path,service)
                    if path.endswith("not-a-uuid") and service:
                        assert a[0]==b[0]==400,(path,a,b)
                    else:assert a==b and a[0] in (200,404),(path,a,b)
                    for auth,correct in ((False,True),(True,False)):
                        a,b=pair(path,service,auth,correct)
                        assert a==b and a[0] in (401,403),(path,a,b)
            # Genuine allow-list extensions not present in this branch's
            # concrete catalog: never misrepresent them as forbidden.
            a,b=pair("/subtitle/agents/videos")
            assert a[0]==200 and b in (a,(501,{"detail":"C handler is not migrated yet"})),(a,b)
            a,b=pair("/subtitle/task_queue/settings")
            assert a==(405,{"detail":"Method Not Allowed"}) and b in (a,(501,{"detail":"C handler is not migrated yet"})),(a,b)
            for path in ("/subtitle/agents/videos","/subtitle/task_queue/settings"):
                assert pair(path,True)==[(404,{"detail":"Not Found"})]*2
            # Avoid calling /subtitle/asr/runtime or hardware/model routes:
            # genuine allowlist, may access runtime/files. Source checked only.
            aliases=["/subtitle/translate/%73ettings","/subtitle/translate/./settings",
                     "/subtitle/translate//settings","/subtitle/translate%2F..%2Ftranslate/settings"]
            mismatches=[]
            for path in aliases:
                for service in (False,True):
                    a,b=pair(path,service)
                    if a!=b:
                        assert a[0]==404 and b[0]==200,(path,a,b)
                        mismatches.append((path,service))
            assert before==snapshot()
            print("PASS subtitle browser denial/auth, concrete read DTOs, separate HMAC, DB unchanged; known raw aliases",mismatches,flush=True)
            if args.require_raw_path_fidelity:assert not mismatches,mismatches
    finally:
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
