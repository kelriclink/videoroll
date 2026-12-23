#!/usr/bin/env python3
"""Actual Rust/C quality report route, temp storage + isolated PG18 only."""
import json
import os
import pathlib
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test

T=str(uuid4()); EMPTY=str(uuid4()); MISSING=str(uuid4())
W=str(uuid4()); N="345678ab-1111-4111-8111-000000000001"
N2="345678ab-1111-4111-8111-000000000002"
L="345678ab-2222-4222-8222-000000000001"; L2="345678ab-2222-4222-8222-000000000002"
PATH=lambda task:f"/subtitle/tasks/{task}/quality"
KEY=f"sub/{T}/quality.json"
def j(v): return fixture.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"
def s(q): return fixture.sql(q)
def legacy(key,job=L):
    req={} if key is None else {"artifacts":{"subtitle_quality_key":key}}
    s(f"UPDATE subtitle_jobs SET request_json={j(req)} WHERE id='{job}'")
def available(job,report,key=None):
    result={"available":True,"job_id":job,"report":report}
    if key is not None:result["key"]=key
    return (200,result)
def absent(job):return 200,{"available":False,"job_id":job,"report":None}
def fail(code,detail):return code,{"detail":detail}
def seed():
    s(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
         VALUES('{T}','youtube','https://example.invalid/q','authorized','created','rust'),
               ('{EMPTY}','youtube','https://example.invalid/empty','authorized','created','rust');
         INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
         VALUES('{W}','{T}',1,'running','subtitle','{{}}');""")
def native(result,state="succeeded",job=N,when="2026-01-02",generation=1):
    s(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,
         generation,status,result_json,created_at)
         VALUES('{job}','fixture:{job}','rust-v2','{W}','{T}','subtitle',{generation},'{state}',{j(result)},'{when}')
         ON CONFLICT(id) DO UPDATE SET status=EXCLUDED.status,result_json=EXCLUDED.result_json,created_at=EXCLUDED.created_at""")
def snapshot():
    return s(f"""SELECT jsonb_build_object('tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t WHERE id IN ('{T}','{EMPTY}')),
         'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j WHERE task_id='{T}'),
         'legacy',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitle_jobs s WHERE task_id='{T}'))::text""")
def main():
    instances=[]
    try:
        db=fixture.initialize();seed();async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-quality-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
            for binary in (fixture.RUST,fixture.C):
                instances.append(read.service(binary,root,db))
            endpoints=[(i[2],p,h) for i,p,h in zip(instances,("/api/v1","/api/v1","",""),
                                                  (read.API,read.API,read.HEADER,read.HEADER))]
            count=0
            def paired(expected,task=T,auth=True,status_only=False):
                nonlocal count
                before=snapshot()
                actual=[read.call(port,p+PATH(task),h if auth else {}) for port,p,h in endpoints]
                if status_only: assert all(a[0]==expected for a in actual),(task,expected,actual)
                else: assert all(a==expected for a in actual),(task,expected,actual)
                assert snapshot()==before
                count+=1
            paired(fail(404,"resource not found: task not found"),MISSING)
            paired(fail(404,"resource not found: subtitle job not found"),EMPTY)
            paired(fail(404,"resource not found: subtitle job not found"))
            paired(401,T,False,True)
            # No legacy/native data before auth. Native receipt requires Rust owner,
            # succeeded state, object report and no later original row.
            quality={"version":1,"score":0.94,"nested":{"created_at":"opaque","items":[1,None,"你好"]}}
            native({"subtitle_quality":quality,"unrelated":"not returned"})
            paired(available(N,quality))
            for state in ("pending","running","failed","canceled"):
                native({"subtitle_quality":quality},state);paired(absent(N))
            for result in ({},{"subtitle_quality":None},{"subtitle_quality":[1]},{"subtitle_quality":"text"}):
                native(result);paired(absent(N))
            native({"subtitle_quality":{}});paired(available(N,{}))
            # Complete receipt decode occurs before selecting report/state;
            # ignored huge numeric JSONB field cannot bypass serde validity.
            s(f"UPDATE operation_inbox SET result_json='{{\"subtitle_quality\":{{}},\"ignored\":1e400}}'::jsonb WHERE id='{N}'")
            paired(fail(500,"internal server error"))
            s(f"UPDATE operation_inbox SET status='failed' WHERE id='{N}'")
            paired(fail(500,"internal server error"))
            # Native ignored receipt size is bounded in C before libpq transfer.
            s(f"UPDATE operation_inbox SET status='succeeded',result_json=jsonb_build_object('subtitle_quality','{{}}'::jsonb,'ignored',repeat('x',4194304)) WHERE id='{N}'")
            before=s(f"SELECT md5(result_json::text) FROM operation_inbox WHERE id='{N}'")
            for port,p,h in (endpoints[0],endpoints[2]):assert read.call(port,p+PATH(T),h)==available(N,{})
            for port,p,h in (endpoints[1],endpoints[3]):assert read.call(port,p+PATH(T),h)==fail(503,"subtitle report exceeds response budget")
            assert s(f"SELECT md5(result_json::text) FROM operation_inbox WHERE id='{N}'")==before
            native({"subtitle_quality":quality})
            s(f"UPDATE tasks SET runtime_owner='python' WHERE id='{T}'")
            paired(fail(404,"resource not found: subtitle job not found"))
            s(f"INSERT INTO subtitle_jobs(id,task_id,status,created_at) VALUES('{L}','{T}','failed','2026-01-01')")
            paired(absent(L))
            s(f"UPDATE tasks SET runtime_owner='rust' WHERE id='{T}'")
            paired(available(N,quality))
            # Equal timestamp does not shadow native. Exact tiebreak on native id.
            s(f"UPDATE subtitle_jobs SET created_at='2026-01-02' WHERE id='{L}'")
            paired(available(N,quality))
            native({"subtitle_quality":{"tie":2}},job=N2,generation=2)
            paired(available(N2,{"tie":2}))
            native({"subtitle_quality":{"tie":2}},"failed",job=N2,generation=2)
            paired(absent(N2))
            s(f"UPDATE subtitle_jobs SET created_at='2026-01-03' WHERE id='{L}'")
            paired(absent(L))
            s(f"INSERT INTO subtitle_jobs(id,task_id,status,created_at) VALUES('{L2}','{T}','queued','2026-01-03')")
            paired(absent(L2))
            s(f"UPDATE subtitle_jobs SET request_json='{{\"ignored\":1e400}}'::jsonb WHERE id='{L2}'")
            paired(fail(500,"internal server error"))
            s(f"UPDATE subtitle_jobs SET request_json=jsonb_build_object('ignored',repeat('x',4194304)) WHERE id='{L2}'")
            before=s(f"SELECT md5(request_json::text) FROM subtitle_jobs WHERE id='{L2}'")
            for port,p,h in (endpoints[0],endpoints[2]):assert read.call(port,p+PATH(T),h)==absent(L2)
            for port,p,h in (endpoints[1],endpoints[3]):assert read.call(port,p+PATH(T),h)==fail(503,"subtitle report exceeds response budget")
            assert s(f"SELECT md5(request_json::text) FROM subtitle_jobs WHERE id='{L2}'")==before
            for value in ("", " \u3000 ", 7, None, []):
                legacy(value,L2);paired(absent(L2))
            # Legacy file report accepts any JSON value, even when job isn't succeeded.
            file=root/KEY;file.parent.mkdir(parents=True);legacy(" \u3000"+KEY+"\u3000 ",L2)
            for val in (quality,[],[1,"汉字"],None,True,"text",7,{"escaped":"[ { \\\" } ]"}):
                file.write_text(json.dumps(val,ensure_ascii=False))
                paired(available(L2,val,KEY))
            # Duplicate last and depth boundaries.
            file.write_text('{"a":1,"a":{"nested":2,"nested":3}}')
            paired(available(L2,{"a":{"nested":3}},KEY))
            file.write_text("["*127+"0"+"]"*127)
            nested=0
            for _ in range(127):nested=[nested]
            paired(available(L2,nested,KEY))
            for raw in (b"",b"{",b"\xff",b"["*128+b"0"+b"]"*128):
                file.write_bytes(raw);paired(fail(400,"invalid input: subtitle artifact JSON invalid"))
            file.write_bytes(b"null"+b" "*(2*1024*1024-4))
            paired(available(L2,None,KEY))
            file.write_bytes(b"null"+b" "*(2*1024*1024-3))
            paired(fail(400,"invalid input: subtitle JSON artifact exceeds 2 MiB"))
            file.unlink();paired(fail(404,"resource not found: artifact not found"))
            for invalid in ("../outside.json","/absolute.json","a//b","a/./b","a\\b","a\u0085b","x"*1025):
                # Unicode NEL in key has control char, not a leading/trailing trim.
                legacy(invalid,L2);paired(fail(400,"invalid input: invalid storage key"))
            # Synthetic in-root and out-of-root link targets both denied.
            with tempfile.TemporaryDirectory(prefix="vr-quality-outside-") as outside:
                target=pathlib.Path(outside)/"canary.json";target.write_text('{"outside":true}')
                legacy(KEY,L2);file.symlink_to(target)
                paired(fail(400,"invalid input: symbolic link in storage path"))
                file.unlink();inside=root/"canary.json";inside.write_text('{"inside":true}')
                file.symlink_to(inside);paired(fail(400,"invalid input: symbolic link in storage path"))
                file.unlink()
                link=root/"linked-dir";link.symlink_to(pathlib.Path(outside),target_is_directory=True)
                legacy("linked-dir/canary.json",L2)
                paired(fail(400,"invalid input: symbolic link in storage path"))
            legacy(KEY,L2);file.mkdir();paired(fail(500,"internal server error"));file.rmdir()
            os.mkfifo(file)
            # Rust filesystem read could block on FIFO; only exercise C safe nonblocking regular file guard.
            for port,p,h in (endpoints[1],endpoints[3]):
                start=time.monotonic()
                assert read.call(port,p+PATH(T),h)==fail(500,"internal server error")
                assert time.monotonic()-start<1.0
            file.unlink();file.write_text('{"final":true}')
            paired(available(L2,{"final":True},KEY))
            paired(available(L2,{"final":True},KEY),T.replace("-",""))
            for port,p,h in endpoints:
                got=read.call(port,p+PATH("not-uuid"),h)
                assert got[0]==(404 if p else 400),got
            # Concurrency: one diagnostic DB connection stays available while two
            # bounded report workers compete; third rejected, health/knowledge read responsive.
            for port,p,h in (endpoints[1],endpoints[3]):
                with ThreadPoolExecutor(max_workers=3) as pool:
                    with async_test.locked("operation_inbox"):
                        a=pool.submit(read.call,port,p+PATH(T),h)
                        async_test.wait_for(lambda:async_test.waiting("WITH newest AS"))
                        b=pool.submit(read.call,port,p+PATH(T),h)
                        time.sleep(.2)
                        assert read.call(port,p+PATH(T),h)==fail(503,"workdir scanner busy")
                        async_test.health(port)
                        start=time.monotonic()
                        assert read.call(port,p+"/subtitle/knowledge/items",h)[0]==200
                        assert time.monotonic()-start<1.0
                        assert a.result(timeout=6)[0]==500
                        assert b.result(timeout=6)[0]==500
                assert read.call(port,p+PATH(T),h)==available(L2,{"final":True},KEY)
            print(f"PASS {count} actual Rust/C dual-entry quality report cases, ownership/ties/opaque files, auth, safe FS; bounded DB concurrency/health")
    finally:
        for inst in reversed(instances):fixture.stop(inst)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
