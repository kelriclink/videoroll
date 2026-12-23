#!/usr/bin/env python3
"""Actual original Rust/C GET context DTO; isolated DB and synthetic artifacts."""
import contextlib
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
import subtitle_quality_differential as quality
import subtitle_queue_async as async_test

T,EMPTY,MISSING,L,L2=quality.T,quality.EMPTY,quality.MISSING,quality.L,quality.L2
KEY=f"sub/{T}/translation_context/context.json"
PATH=lambda task:f"/subtitle/tasks/{task}/translation-context"
MEM={"version":1,"topic":"","style_notes":"","characters":[],"terminology":[],"ambiguities":[]}
def response(job,memory=None,summary="",key=None):
    body={"available":key is not None,"job_id":job,"summary":summary,
          "memory":MEM if memory is None else memory,"affected_indices":[]}
    if key is not None:body["key"]=key
    return 200,body
def fail(code,detail):return code,{"detail":detail}
def s(q):return fixture.sql(q)
def set_key(key,job=L2):
    request={} if key is None else {"artifacts":{"translation_context_key":key,"subtitle_quality_key":"unrelated.json"}}
    s(f"UPDATE subtitle_jobs SET request_json={quality.j(request)} WHERE id='{job}'")
@contextlib.contextmanager
def locked_subtitle_jobs():
    label="vr-context-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres",
        "-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN;LOCK TABLE subtitle_jobs IN ACCESS EXCLUSIVE MODE;SELECT pg_sleep(60);COMMIT;"],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    try:
        pid=async_test.wait_for(lambda:s(f"""SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid
        WHERE a.application_name='{label}' AND l.relation='subtitle_jobs'::regclass AND l.mode='AccessExclusiveLock' AND l.granted"""))
        yield
    finally:
        if pid:s(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
def main():
    instances=[]
    try:
        db=fixture.initialize();quality.seed();async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-context-get-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C): instances.append(fixture.start(binary,root,db))
            for binary in (fixture.RUST,fixture.C): instances.append(read.service(binary,root,db))
            endpoints=[(i[2],p,h) for i,p,h in zip(instances,("/api/v1","/api/v1","",""),
                                                  (read.API,read.API,read.HEADER,read.HEADER))]
            count=0
            def paired(expected=None,task=T,auth=True,status_only=False):
                nonlocal count
                before=quality.snapshot()
                actual=[read.call(port,p+PATH(task),h if auth else {}) for port,p,h in endpoints]
                if status_only: assert all(a[0]==expected for a in actual),(task,expected,actual)
                else:
                    assert all(a==actual[0] for a in actual),[str(a)[:500] for a in actual]
                    if expected is not None:assert actual[0]==expected,(task,expected,actual[0])
                assert quality.snapshot()==before
                count+=1
                return actual[0]
            paired(fail(404,"resource not found: task not found"),MISSING)
            paired(fail(404,"resource not found: subtitle job not found"),EMPTY)
            paired(401,T,False,True)
            quality.native({"translation_context":{"summary":"native ignored"}})
            paired(fail(404,"resource not found: subtitle job not found"))
            s(f"INSERT INTO subtitle_jobs(id,task_id,status,created_at) VALUES('{L}','{T}','failed','2026-01-01')")
            paired(response(L))
            # Native even newer or malformed result has no effect on context.
            s(f"UPDATE operation_inbox SET result_json='{{\"ignored\":1e400}}'::jsonb WHERE task_id='{T}'")
            paired(response(L))
            s(f"UPDATE tasks SET runtime_owner='python' WHERE id='{T}'")
            paired(response(L))
            s(f"UPDATE tasks SET runtime_owner='rust' WHERE id='{T}'")
            s(f"INSERT INTO subtitle_jobs(id,task_id,status,created_at) VALUES('{L2}','{T}','queued','2026-01-01')")
            paired(response(L2))
            for v in (""," \u3000 ",None,[],{},3,False):
                set_key(v);paired(response(L2))
            s(f"UPDATE subtitle_jobs SET request_json='{{\"ignored\":1e400}}'::jsonb WHERE id='{L2}'")
            paired(fail(500,"internal server error"))
            set_key(" \u3000"+KEY+"\u3000 ")
            file=root/KEY;file.parent.mkdir(parents=True)
            def put(val,expected=None,raw=False):
                file.write_text(val if raw else json.dumps(val,ensure_ascii=False),encoding="utf-8")
                before=file.read_bytes()
                result=paired(expected)
                assert file.read_bytes()==before
                return result
            for val in (None,True,[],["x"],"summary",1,{},{"summary":False,"memory":[]},
                        {"summary":5,"memory":{"topic":3,"characters":{},"terminology":True,"ambiguities":None}}):
                put(val,response(L2,key=KEY))
            # Preserve raw summary byte content and collapse only memory fields.
            original={"summary":" \u3000Title\nA\u0000B ","memory":{
              "version":99,"topic":"  Deep \u0085 space \u3000 ","style_notes":" \t clear\n captions ",
              "characters":[{"name":"Alice","target_name":" 爱丽丝 ","aliases":[" A ","A","Ally",None,"  ",3],
                             "role":" lead ","notes":" note\u0000x ","ignored":"private"},
                            {"name":"","target_name":"  乙  "},{"name":"","target_name":""},False],
              "terminology":[{"source":"warp   drive","target":"曲速引擎","meaning":" engine "},
                             {"source":"invalid","target":""}],
              "ambiguities":[{"term":"drive","resolution":"发动机"},{"term":"bad","resolution":""}],
              "recent_scene":{"scene_id":-3,"summary":" arrival \u3000 at station "},"private":"not returned"}}
            expected=dict(MEM,topic="Deep space",style_notes="clear captions",
                characters=[{"name":"Alice","target_name":"爱丽丝","aliases":["A","Ally"],"role":"lead","notes":"note\u0000x"},
                            {"name":"乙","target_name":"乙","role":"","notes":""}],
                terminology=[{"source":"warp drive","target":"曲速引擎","meaning":"engine"}],
                ambiguities=[{"term":"drive","resolution":"发动机"}],
                recent_scene={"scene_id":1,"summary":"arrival at station"})
            put(original,response(L2,expected,original["summary"],KEY))
            # Exact scalar truncation including whitespace separator on cut,
            # UTF-8 astral characters, aliases case-sensitive and first eight.
            long={"summary":"🦀"*501,"memory":{"topic":"a"*499+" \u3000b",
                   "style_notes":" \u3000"+"🦀"*501,
                   "characters":[{},{"name":"名"*121,"target_name":"🦀"*121,
                       "role":"r"*239+"  X","notes":"n"*501,
                       "aliases":["i","I"," i "]+[str(i) for i in range(10)]}]+
                       [{"name":str(i)} for i in range(40)],
                   "terminology":[None,{"source":"s"*159+" x","target":"🦀"*161,"meaning":"m"*501}]+
                                 [{"source":"T"+str(i),"target":"Y"} for i in range(70)],
                   "ambiguities":[[],{"term":"x"*161,"resolution":"r"*501}]+
                                  [{"term":str(i),"resolution":"v"} for i in range(40)],
                   "recent_scene":{"scene_id":2**63-1,"summary":"🦀"*801}}}
            status,out=put(long)
            assert status==200 and len(out["summary"])==500 and out["summary"]=="🦀"*500
            m=out["memory"];assert m["topic"]=="a"*499+" " and m["style_notes"]=="🦀"*500
            assert len(m["characters"])==32 and len(m["terminology"])==64 and len(m["ambiguities"])==32
            c=m["characters"][0];assert c["name"]=="名"*120 and c["target_name"]=="🦀"*120
            assert c["role"]=="r"*239+" " and c["notes"]=="n"*500
            assert c["aliases"]==["i","I","0","1","2","3","4","5"]
            assert m["terminology"][0]["source"]=="s"*159+" "
            assert m["recent_scene"]=={"scene_id":2**63-1,"summary":"🦀"*800}
            for scene in (None,{},{"scene_id":0,"summary":" \u3000 "},{"scene_id":1.0,"summary":"a"},
                          {"scene_id":2**63,"summary":"a"},{"scene_id":"2","summary":"a"},
                          {"scene_id":5,"summary":"\u200b"},
                          {"scene_id":-8,"summary":"\u0000"}):
                put({"memory":{"recent_scene":scene}})
            put('{"summary":"old","summary":"new","memory":{"topic":"old","topic":"new",'
                '"characters":[{"name":"a","name":"b","aliases":[" x ","x"]}]}}',raw=True)
            # whitespace/control distinction: Rust Unicode White_Space, U+001C/zero-width stay.
            put({"memory":{"topic":"a\u001cb\u200bc\u0085d","characters":[{"name":"\u0000"}]}})
            put({"memory":{"characters":[None]*12000+[{"name":"later"}],
                           "terminology":[[]]*12000+[{"source":"a","target":"b"}],
                           "ambiguities":[{}]*12000+[{"term":"a","resolution":"b"}]}})
            for raw in (b"",b"{",b"\xff",b"["*128+b"0"+b"]"*128):
                file.write_bytes(raw);paired(fail(400,"invalid input: subtitle artifact JSON invalid"))
            file.write_bytes(b"null"+b" "*(2*1024*1024-4));paired(response(L2,key=KEY))
            file.write_bytes(b"null"+b" "*(2*1024*1024-3));paired(fail(400,"invalid input: subtitle JSON artifact exceeds 2 MiB"))
            file.unlink();paired(fail(404,"resource not found: artifact not found"))
            for bad in ("../outside.json","/outside.json","a//b","a\\b","a\u0085b","x"*1025):
                set_key(bad);paired(fail(400,"invalid input: invalid storage key"))
            set_key(KEY)
            with tempfile.TemporaryDirectory(prefix="vr-context-outside-") as outside:
                target=pathlib.Path(outside)/"canary.json";target.write_text('{"summary":"canary"}')
                file.symlink_to(target);paired(fail(400,"invalid input: symbolic link in storage path"));file.unlink()
                link=root/"canary.json";link.write_text('{"summary":"inside"}')
                file.symlink_to(link);paired(fail(400,"invalid input: symbolic link in storage path"));file.unlink()
            file.mkdir();paired(fail(500,"internal server error"));file.rmdir()
            os.mkfifo(file)
            for port,p,h in (endpoints[1],endpoints[3]):
                start=time.monotonic()
                assert read.call(port,p+PATH(T),h)==fail(500,"internal server error")
                assert time.monotonic()-start<1.0
            file.unlink();file.write_text('{"summary":"final"}')
            paired(response(L2,summary="final",key=KEY))
            paired(response(L2,summary="final",key=KEY),T.replace("-",""))
            for port,p,h in endpoints:
                got=read.call(port,p+PATH("not-uuid"),h)
                assert got[0]==(404 if p else 400),got
            # Context has no native DB dependency and doesn't block behind native receipt lock.
            with async_test.locked("operation_inbox"):
                for port,p,h in endpoints:assert read.call(port,p+PATH(T),h)==response(L2,summary="final",key=KEY)
            for port,p,h in (endpoints[1],endpoints[3]):
                with ThreadPoolExecutor(max_workers=3) as pool:
                    with locked_subtitle_jobs():
                        a=pool.submit(read.call,port,p+PATH(T),h)
                        async_test.wait_for(lambda:async_test.waiting("SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304"))
                        b=pool.submit(read.call,port,p+PATH(T),h)
                        time.sleep(.2)
                        assert read.call(port,p+PATH(T),h)==fail(503,"workdir scanner busy")
                        async_test.health(port)
                        start=time.monotonic()
                        assert read.call(port,p+"/subtitle/knowledge/items",h)[0]==200
                        assert time.monotonic()-start<1.0
                        assert a.result(timeout=6)[0]==500
                        assert b.result(timeout=6)[0]==500
                assert read.call(port,p+PATH(T),h)==response(L2,summary="final",key=KEY)
            # PUT is not implemented by this batch; no pointer changes or writes.
            print(f"PASS {count} actual Rust/C dual-entry translation-context GET cases; no native receipt dependency, normalized DTO, safe files and DB lock/health")
    finally:
        for inst in reversed(instances):fixture.stop(inst)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
