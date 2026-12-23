#!/usr/bin/env python3
"""Real isolated Rust/C manual context PUT, file/DB rollback and serialization."""
import http.client
import json
import pathlib
import re
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
import subtitle_quality_differential as quality
import subtitle_translation_context_differential as context
import subtitle_queue_async as async_test

OLD={"summary":" previous ","memory":{"characters":[{"name":"Alice","target_name":"旧","aliases":["Ally"]}],
                                      "terminology":[{"source":"PCB","target":"旧板"}]}}
NEW={"summary":"  New \u3000 title  ","memory":{"characters":[{"name":"Alice","target_name":"新","aliases":["Ally"]}],
    "terminology":[{"source":"PCB","target":"电路板"}],"topic":"  Tech  "}}
ROWS=[{"text":"Alice says hi"},None,{"text":"PCBA"},{"secondary_text":"PCB"},{"text":"PCB"},
      {"text":"Ally"},{"text":"xAlice"},{"text":"\u0000 PCB"}]
def s(q):return fixture.sql(q)
def j(v):return quality.j(v)
def path(task):return f"/subtitle/tasks/{task}/translation-context"
def get_pointer(c):
    return json.loads(s(f"SELECT request_json::text FROM subtitle_jobs WHERE id='{c['job']}'"))
def state(c):
    return s(f"""SELECT jsonb_build_object('jobs',(SELECT jsonb_agg(to_jsonb(x) ORDER BY id) FROM subtitle_jobs x WHERE task_id='{c['task']}'),
         'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{c['task']}'),
         'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE task_id='{c['task']}'))::text""")
def files(root,c):
    return {p.name:p.read_bytes() for p in (root/c["directory"]).glob("*") if p.is_file() and not p.is_symlink()}
def seed(root,owner="rust",missing=False,old=OLD,request_object=True):
    task,job,earlier,asset,asset2=[str(uuid4()) for _ in range(5)]
    directory=f"sub/{task}/translation_context";prior=directory+"/old.json"
    latest=f"sub/{task}/segments.json";stale=f"sub/{task}/stale.json"
    req={"artifacts":{"translation_context_key":prior,"other":"preserve"},"extra":{"unchanged":True}}
    if not request_object:req=[1,2]
    s(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
       VALUES('{task}','youtube','https://example.invalid/sub','authorized','created','{owner}');
       INSERT INTO subtitle_jobs(id,task_id,status,request_json,created_at,updated_at)
       VALUES('{earlier}','{task}','succeeded','{{}}','2026-01-01','2026-01-01'),
       ('{job}','{task}','failed',{j(req)},'2026-01-02','2026-01-02');
       INSERT INTO assets(id,task_id,kind,storage_key,created_at)
       VALUES('{asset}','{task}','segments_json','{stale}','2026-01-01'),
       ('{asset2}','{task}','segments_json','{latest}','2026-01-02');""")
    (root/directory).mkdir(parents=True)
    if not missing:(root/prior).write_text(json.dumps(old,ensure_ascii=False))
    (root/latest).write_text(json.dumps(ROWS,ensure_ascii=False));(root/stale).write_text('[{"text":"wrong"}]')
    return dict(task=task,job=job,earlier=earlier,prior=prior,directory=directory,latest=latest,request=req)
def payload_fields(v):
    return {k:v[k] for k in ("available","summary","memory","changed_terms","affected_indices")}

def raw_fields(port,request_path,body,fields,headers):
    raw=json.dumps(body).encode()
    request=(f"PUT {request_path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(raw)}\r\n".encode()+
             b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+
             b"".join(b"Content-Type: "+value+b"\r\n" for value in fields)+b"\r\n"+raw)
    with socket.create_connection(("127.0.0.1",port),timeout=10) as sock:
        sock.sendall(request)
        try:
            response=http.client.HTTPResponse(sock);response.begin()
            status=response.status;value=response.read()
            try:value=json.loads(value)
            except ValueError:value=value.decode(errors="replace")
            return status,value
        except (OSError,http.client.HTTPException):return None,None
def main():
    instances=[]
    try:
        db=fixture.initialize();write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-context-write-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):instances.append(fixture.start(binary,root,db))
            for binary in (fixture.RUST,fixture.C):instances.append(read.service(binary,root,db))
            endpoints=[(i[2],p,h) for i,p,h in zip(instances,("/api/v1","/api/v1","",""),
                                    (read.API,read.API,read.HEADER,read.HEADER))]
            count=0;wire_count=0
            def put(i,c,body,headers=True,media="application/json"):
                port,p,h=endpoints[i]
                return write.call(port,p+path(c["task"]),"PUT",body,h if headers else {},media)
            def checked(i,c,result,previous):
                status,v=result
                assert status==200,(i,result)
                assert v["available"] and v["job_id"]==c["job"]
                key=v["key"]
                assert re.fullmatch(re.escape(c["directory"])+r"/manual-[0-9a-f]{32}\.json",key),key
                assert key!=previous and (root/key).is_file()
                req=get_pointer(c)
                assert req["artifacts"]["translation_context_key"]==key
                if isinstance(c["request"],dict):
                    assert req["artifacts"]["other"]=="preserve" and req["extra"]=={"unchanged":True}
                assert json.loads((root/key).read_text())=={"version":1,"summary":v["summary"],"memory":v["memory"]}
                port,p,h=endpoints[i];got=read.call(port,p+path(c["task"]),h)
                assert got==(200,{"available":True,"job_id":c["job"],"key":key,
                    "summary":v["summary"],"memory":v["memory"],"affected_indices":[]}),got
                assert s(f"SELECT request_json::text FROM subtitle_jobs WHERE id='{c['earlier']}'")=="{}"
                assert s(f"SELECT updated_at>'2026-01-02'::timestamptz FROM subtitle_jobs WHERE id='{c['job']}'")=="t"
                return v
            def paired_success(base,body,owner="rust",missing=False,request_object=True,cs=None):
                nonlocal count
                if cs is None:cs=[seed(root,owner,missing,request_object=request_object) for _ in range(2)]
                result=[]
                for offset,c in enumerate(cs):
                    before=files(root,c);pointer=get_pointer(c)
                    prior=pointer.get("artifacts",{}).get("translation_context_key") if isinstance(pointer,dict) else None
                    v=checked(base+offset,c,put(base+offset,c,body),prior)
                    after=files(root,c)
                    assert len(after)==len(before)+1 and all(after[k]==x for k,x in before.items())
                    assert not list((root/c["directory"]).glob(".vr-*"))
                    result.append(v)
                assert payload_fields(result[0])==payload_fields(result[1]),result
                count+=1
                return cs,result[0]
            def paired_failure(base,cs,body,status,expected=None,headers=True,media="application/json"):
                nonlocal count
                for offset,c in enumerate(cs):
                    before=state(c);prior=files(root,c)
                    got=put(base+offset,c,body,headers,media)
                    assert got[0]==status,(base,offset,got,status)
                    if expected is not None:assert got[1]=={"detail":expected},got
                    assert state(c)==before and files(root,c)==prior
                count+=1
            for base in (0,2):
                # Raw header admission: a valid body + authorized existing job
                # would mutate if MIME gate were bypassed. Check pointer and
                # actual file bytes for every denial, both entry points.
                rejected=[seed(root) for _ in range(2)]
                for fields in ((b"application/json\x00junk",),
                    (b"application/json; charset=utf-8\x00junk",),
                    (b"application/json",b"text/plain\x00junk"),
                    (b"application/json\x00junk",b"application/json")):
                    for offset,c in enumerate(rejected):
                        port,p,h=endpoints[base+offset];before=state(c);prior=files(root,c)
                        got=raw_fields(port,p+path(c["task"]),NEW,fields,h)
                        assert got[0] in ((None,400) if offset==0 else (415,)),(fields,offset,got)
                        assert state(c)==before and files(root,c)==prior
                    wire_count+=1
                for fields in ((b"application/json ; x=y",),(b"application/json; x =y",),
                    (b"application/json; x= y",),(b"application/json; x=y ;z=v",),
                    (b"text/plain",b"application/json"),(b"application/json; x",b"application/json")):
                    for offset,c in enumerate(rejected):
                        port,p,h=endpoints[base+offset];before=state(c);prior=files(root,c)
                        got=raw_fields(port,p+path(c["task"]),NEW,fields,h)
                        assert got[0]==415,(fields,offset,got)
                        assert state(c)==before and files(root,c)==prior
                    wire_count+=1
                for fields in ((b"application/vnd.video+json",),
                    (b"application/json+vnd",),
                    (b"application/json; charset=utf-8",),
                    (b"application/json",b"text/plain"),
                    (b"application/json",b"application/json; x"),
                    (b"application/json",b"")):
                    values=[]
                    for offset in range(2):
                        c=seed(root);prior=files(root,c);port,p,h=endpoints[base+offset]
                        got=checked(base+offset,c,raw_fields(port,p+path(c["task"]),NEW,fields,h),c["prior"])
                        after=files(root,c);assert len(after)==len(prior)+1 and all(after[k]==v for k,v in prior.items())
                        values.append(got)
                    assert payload_fields(values[0])==payload_fields(values[1])
                    wire_count+=1
                cs,v=paired_success(base,NEW,owner="rust" if base==0 else "python")
                assert v["changed_terms"]==["Ally","Alice","PCB"] and v["affected_indices"]==[1,4,5,7],v
                assert v["summary"]=="New \u3000 title"
                paired_success(base,{"summary":"","memory":{"topic":"updated"}},cs=cs)
                paired_success(base,{"summary":"   ","memory":{"topic":"updated 2"}},cs=cs)
                for body in ({},{"memory":{}},{"memory":{"characters":[{}]}},{"summary":"ignore"},[]):
                    paired_failure(base,cs,body,400,
                      "invalid input: translation context requires object" if body==[] else "invalid input: translation context memory cannot be empty")
                paired_failure(base,cs,NEW,401,headers=False)
                paired_failure(base,cs,b"{",400)
                paired_failure(base,cs,NEW,415,media="text/plain")
                paired_failure(base,cs,b'"'+b'x'*(2*1024*1024)+b'"',413)
                paired_success(base,NEW,missing=True)
                paired_success(base,NEW,request_object=False)
                paired_success(base,dict(NEW,key="../outside.json",job_id="fake",affected_indices=[999]))
                # Generated artifact path must not follow a symlink in its
                # task directory, even without a previous key.
                symlink_cases=[seed(root,missing=True,request_object=False) for _ in range(2)]
                with tempfile.TemporaryDirectory(prefix="vr-context-outside-write-") as outside:
                    for c in symlink_cases:
                        folder=root/c["directory"];folder.rmdir();folder.symlink_to(pathlib.Path(outside),target_is_directory=True)
                    paired_failure(base,symlink_cases,NEW,400,"invalid input: symbolic link in storage path")
                    assert not list(pathlib.Path(outside).iterdir())
                    for c in symlink_cases:(root/c["directory"]).unlink()
                # No asset or malformed latest: original doesn't fall back to stale file.
                bad=[seed(root) for _ in range(2)]
                for c in bad:(root/c["latest"]).write_text("{")
                _,v=paired_success(base,NEW,cs=bad);assert v["affected_indices"]==[]
                bad=[seed(root) for _ in range(2)]
                for c in bad:(root/c["prior"]).write_text("{")
                paired_failure(base,bad,NEW,400,"invalid input: subtitle artifact JSON invalid")
                for c in bad:
                    s(f"UPDATE subtitle_jobs SET request_json=jsonb_build_object('artifacts',jsonb_build_object('translation_context_key','../bad')) WHERE id='{c['job']}'")
                paired_failure(base,bad,NEW,400,"invalid input: invalid storage key")
                # Missing task and no job; no artifact created.
                for offset in range(2):
                    task=str(uuid4());c={"task":task}
                    assert put(base+offset,c,NEW)==(404,{"detail":"resource not found: task not found"})
                    s(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','created','rust')")
                    assert put(base+offset,c,NEW)==(404,{"detail":"resource not found: subtitle job not found"})
                # Definite UPDATE failure must unlink just-installed artifact.
                failcases=[seed(root) for _ in range(2)]
                ids=",".join("'"+c["job"]+"'" for c in failcases)
                s(f"""CREATE FUNCTION manual_context_reject() RETURNS trigger LANGUAGE plpgsql AS $$
                   BEGIN IF NEW.id IN ({ids}) THEN RAISE EXCEPTION 'fixture update rejection'; END IF; RETURN NEW; END $$;
                   CREATE TRIGGER manual_context_reject BEFORE UPDATE ON subtitle_jobs
                   FOR EACH ROW EXECUTE FUNCTION manual_context_reject();""")
                try:paired_failure(base,failcases,NEW,500,"internal server error")
                finally:s("DROP TRIGGER manual_context_reject ON subtitle_jobs;DROP FUNCTION manual_context_reject()")
                # Deferred constraint error is reported during COMMIT. Original Rust
                # deletes; safer C retains our new file when commit outcome is unknown.
                ids=",".join("'"+c["job"]+"'" for c in failcases)
                s(f"""CREATE FUNCTION manual_context_commit_reject() RETURNS trigger LANGUAGE plpgsql AS $$
                   BEGIN IF NEW.id IN ({ids}) THEN RAISE EXCEPTION 'fixture deferred rejection'; END IF; RETURN NEW; END $$;
                   CREATE CONSTRAINT TRIGGER manual_context_commit_reject AFTER UPDATE ON subtitle_jobs
                   DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION manual_context_commit_reject();""")
                try:
                    for offset,c in enumerate(failcases):
                        prior=files(root,c);before=state(c)
                        assert put(base+offset,c,NEW)==(500,{"detail":"internal server error"})
                        assert state(c)==before
                        after=files(root,c)
                        assert all(after[k]==v for k,v in prior.items()) and len(after)==len(prior)+(1 if offset==1 else 0)
                        assert not list((root/c["directory"]).glob(".vr-*"))
                finally:s("DROP TRIGGER manual_context_commit_reject ON subtitle_jobs;DROP FUNCTION manual_context_commit_reject()")
                # C concurrency: first row-lock waiter holds one diagnostic DB
                # lane, second awaits; no files before lock released; third rejects.
                c=seed(root);before=files(root,c);port,p,h=endpoints[base+1]
                first={"memory":{"terminology":[{"source":"first","target":"一"}]}}
                second={"memory":{"terminology":[{"source":"second","target":"二"}]}}
                with ThreadPoolExecutor(max_workers=3) as pool:
                    with context.locked_subtitle_jobs():
                        a=pool.submit(put,base+1,c,first)
                        async_test.wait_for(lambda:async_test.waiting("SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304"))
                        b=pool.submit(put,base+1,c,second)
                        time.sleep(.2)
                        assert put(base+1,c,NEW)==(503,{"detail":"workdir scanner busy"})
                        assert files(root,c)==before
                        async_test.health(port)
                        start=time.monotonic();assert read.call(port,p+"/subtitle/knowledge/items",h)[0]==200
                        assert time.monotonic()-start<1.0
                    av=a.result(timeout=8);bv=b.result(timeout=8)
                assert av[0]==200 and bv[0]==200,(av,bv)
                assert av[1]["key"]!=bv[1]["key"] and get_pointer(c)["artifacts"]["translation_context_key"]==bv[1]["key"]
                assert bv[1]["changed_terms"]==["first","second"],bv
                assert len(files(root,c))==len(before)+2
                # Peer closes while row query is blocked. Once cancellation
                # has been observed, no pointer or file may be changed.
                c=seed(root);before=files(root,c);prior=state(c)
                raw=json.dumps(NEW).encode();head="".join(f"{k}: {v}\r\n" for k,v in h.items())
                with context.locked_subtitle_jobs():
                    sock=socket.create_connection(("127.0.0.1",port),timeout=5)
                    request_path=p+path(c["task"])
                    sock.sendall((f"PUT {request_path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                        f"Content-Type: application/json\r\nContent-Length: {len(raw)}\r\n{head}\r\n").encode()+raw)
                    async_test.wait_for(lambda:async_test.waiting("SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304"))
                    sock.shutdown(socket.SHUT_RDWR);sock.close();time.sleep(.3)
                async_test.wait_for(lambda:not async_test.waiting("SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304"))
                time.sleep(.3)
                assert state(c)==prior and files(root,c)==before
            print(f"PASS {count} paired Rust/C context PUT cases on API and standalone, {wire_count} raw MIME cases; exact DTO/DB pointer/file, rollback+uncertain COMMIT safety and real row-lock serialization")
    finally:
        for inst in reversed(instances):fixture.stop(inst)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
