#!/usr/bin/env python3
"""Original browser-only grouped agent video directory, disposable PG18."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import time
import pathlib
import subprocess
import tempfile
from urllib.parse import urlencode
from uuid import uuid4
import source_recovery_differential as f
import subtitle_dictionary_differential as read

PATH="/subtitle/agents/videos"
def seed():
    ids=[str(uuid4()) for _ in range(8)]
    # One missing task row and one NULL group are intentional, and order
    # ties use stable UUID ordering with NULLS LAST.
    tasks=ids[:7]
    for i,t in enumerate(tasks):
        source=None if i==6 else "https://example.invalid/agent-url-"+str(i)
        meta=["{\"title\":\"ignored\"}","{}", "{\"title\":\" Direct Title \"}","{\"title\":\" \",\"meta\":{\"title\":\" Nested Title \"}}","{}","{}","{}"][i]
        f.sql("INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,publish_meta_json) VALUES("
           +",".join([f.literal(t),"'youtube'",f.literal(source) if source is not None else "NULL","'authorized'","'created'","'rust'",f.literal(meta)+"::jsonb"])+")")
    for i,title in ((0,'{"translated_title":"  中文视频 A ","source_title":"ignored"}'),(1,'{"translated_title":" ","source_title":"  Source Title B "}')):
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES("+f.literal("task.title."+tasks[i])+","+f.literal(title)+"::jsonb,1)")
    running,done,missing=[str(uuid4()) for _ in range(3)]
    f.sql("INSERT INTO subtitle_jobs(id,task_id,status) VALUES("+f.literal(running)+","+f.literal(tasks[0])+",'running'),("+f.literal(done)+","+f.literal(tasks[0])+",'succeeded')")
    values=[]
    def add(task,status="running",job=None,finished=False,stamp="2026-01-01T00:00:00.123456+00:00"):
        values.append("("+",".join([f.literal(str(uuid4())),f.literal(status),f.literal(task) if task else "NULL",f.literal(job) if job else "NULL",
            "'2026-01-01T01:00:00Z'" if finished else "NULL",f.literal(stamp)])+")")
    for job in (None,running,missing):add(tasks[0],job=job)
    add(tasks[0],job=done);add(tasks[0],finished=True)
    for status in ("succeeded","failed","interrupted","error","canceled","cancelled","skipped","partial","unknown"):add(tasks[0],status)
    for t in tasks[1:]:add(t,"succeeded",stamp="2026-01-02T05:30:00+05:30")
    add(ids[7],"running",stamp="2026-01-02T00:00:00Z")
    add(None,"failed",stamp="2026-01-02T00:00:00Z")
    f.sql("INSERT INTO translation_agent_runs(id,status,task_id,subtitle_job_id,finished_at,updated_at) VALUES"+",".join(values))
    return ids
def snap():
    return f.sql("SELECT jsonb_build_object('tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),'runs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM translation_agent_runs r),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM subtitle_jobs j))::text")
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--baseline",action="store_true");args=parser.parse_args()
    instances=[]
    try:
        db=f.initialize()
        ids=seed();before=snap()
        with tempfile.TemporaryDirectory(prefix="vr-agent-videos-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (f.RUST,f.C):
                home=root/binary.name;home.mkdir()
                instances.extend([f.start(binary,home,db),read.service(binary,home,db)])
            def pair(query="",auth=read.API):
                return [read.call(instances[i][2],"/api/v1"+PATH+query,auth) for i in (0,2)]
            valid=[{},{"limit":1},{"limit":0},{"limit":-10},{"limit":999},{"offset":1},{"offset":-1},{"offset":100001},
                   {"limit":50,"offset":3},{"search":"中文视频"},{"search":"  中文视频　 "},{"search":"title"},{"search":"sOuRcE TITLE b"},
                   {"search":"DIRECT TITLE"},{"search":"nested title"},{"search":"agent-url-5"},{"search":"独立调用"},{"search":ids[7][:8].upper()},
                   {"search":"no-match"},{"search": "\u3000\t "},{"search":ids[0]},{"search":"x"*512},{"unknown":"ignored"},
                   {"search":"'; DROP TABLE tasks;--"},{"search":"a&limit=1"},{"search":"a=b"},{"search":"中文"*85+"ab"},
                   {"limit":9223372036854775807},{"offset":-9223372036854775808},{"limit":"+1"},{"search":""}]
            # Baseline prints exact framework errors; later require byte/body parity.
            negative=["?limit=bad","?limit=","?limit","?limit=%201","?limit=9223372036854775808","?limit=-9223372036854775809",
                      "?offset=bad","?offset=","?limit=1&limit=2","?offset=0&offset=1","?search=a&search=b",
                      "?limit=bad&limit=1","?search="+("x"*513),"?search=a%09b","?search=a%C2%85b","?search=a%00b","?search="+("%E4%B8%AD"*171),
                      "?limit=+1","?limit=%2B","?limit=1&%6cimit=2","?search=too%00long&offset=bad"]
            for query in ["?"+urlencode(q) if q else "" for q in valid]+["?%6cimit=1","?search=a%26limit%3D1","?search=a%3Db","?search","?limit=0000000000001"]+negative:
                a,b=pair(query)
                if args.baseline:
                    print("BASELINE",query[:82],a[0],a[1] if a[0]!=200 else "",b[0],flush=True)
                    assert b==(501,{"detail":"C handler is not migrated yet"}),(query,b)
                else:assert a==b,(query,a,b)
                if not query:
                    data={row["task_id"]:row for row in a[1]["videos"]}
                    first=data[ids[0]]
                    assert (first["total"],first["running"],first["succeeded"],first["issues"])==(14,3,1,9)
                    assert first["title"]=="中文视频 A" and first["updated_at"]=="2026-01-01T00:00:00.123456+00:00"
                    assert data[ids[1]]["title"]=="Source Title B" and data[ids[2]]["title"]=="Direct Title" and data[ids[3]]["title"]=="Nested Title"
                    assert data[ids[7]]["title"]=="任务 "+ids[7][:8] and data[None]["title"]=="独立调用"
                    assert a[1]["total"]==9 and a[1]["videos"][-2]["task_id"] is None
            for headers in ({},{"x-videoroll-v2-internal-token":"wrong"}):
                a,b=pair("?limit=bad",headers);assert a==b and a[0]==401
            for query in ("","?limit=bad"):
                for headers,code in ((read.HEADER,404),({},401),({"x-videoroll-internal-token":"bad"},403)):
                    a,b=[read.call(instances[i][2],PATH+query,headers) for i in (1,3)]
                    assert a==b and a[0]==code,(a,b)
            assert before==snap()
            if not args.baseline:
                # Existing decoded-static alias limitation; do not widen the
                # shared ingress parser to disguise the known raw difference.
                mismatches=[]
                for path in ("/subtitle/agents/%76ideos","/subtitle/agents/./videos","/subtitle/agents//videos"):
                    a,b=[read.call(instances[i][2],"/api/v1"+path,read.API) for i in (0,2)]
                    if a!=b:
                        assert a[0]==404 and b[0]==200,(path,a,b)
                        mismatches.append(path)
                print("Known raw path aliases:",mismatches,flush=True)
                # SQL lock timeout is intentional bounded native behavior, and
                # health stays responsive while the async DB lane is blocked.
                lock=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                    "-c","BEGIN; LOCK TABLE translation_agent_runs IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(5); COMMIT;"],
                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                try:
                    for _ in range(50):
                        attempt=subprocess.run(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                            "BEGIN; LOCK TABLE translation_agent_runs IN ACCESS SHARE MODE NOWAIT; ROLLBACK;"],capture_output=True)
                        if attempt.returncode:break
                        time.sleep(.03)
                    else:raise AssertionError("fixture lock not acquired")
                    start=time.monotonic()
                    with ThreadPoolExecutor(1) as executor:
                        blocked=executor.submit(read.call,instances[2][2],"/api/v1"+PATH,read.API)
                        time.sleep(.15)
                        health_start=time.monotonic()
                        assert read.call(instances[2][2],"/health",{})==(200,{"status":"ok","service":"videoroll-v2"})
                        assert time.monotonic()-health_start<1.5
                        assert blocked.result(timeout=6)==(500,{"detail":"internal server error"})
                    assert time.monotonic()-start<5
                finally:lock.communicate(timeout=8)
                a,b=pair();assert a==b and a[0]==200
                # Oversized data is refused before transfer to the C response
                # buffer. Restore exact synthetic fixture source afterwards.
                pred=" WHERE id="+f.literal(ids[0])
                f.sql("UPDATE tasks SET source_url=repeat('x',4300000)"+pred)
                try:
                    assert read.call(instances[2][2],"/api/v1"+PATH,read.API)==(500,{"detail":"internal server error"})
                finally:f.sql("UPDATE tasks SET source_url='https://example.invalid/agent-url-0'"+pred)
                assert before==snap()
                print("PASS SQL timeout, concurrent health, recovery, pre-transfer projection cap")
            print("PASS grouped agent video read/auth/DB unchanged")
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
