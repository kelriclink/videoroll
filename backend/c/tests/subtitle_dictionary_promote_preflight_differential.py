#!/usr/bin/env python3
"""Partial promote preflight: isolated original Rust/C API + service HMAC.

Valid no-key Rust/C can now write only isolated synthetic knowledge rows.
Configured/unsupported C remains 501 before any secret retrieval/model/network.
"""
import http.client
import json
import pathlib
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write

S,GOOD,EMPTY,OBJECT,SPACE,MISSING=[str(uuid4()) for _ in range(6)]
PATH="/subtitle/dictionaries/promote"
def reset():
    fixture.sql(f"""DELETE FROM translation_knowledge_items;
      DELETE FROM translation_dictionary_sources WHERE id='{S}';
      INSERT INTO translation_dictionary_sources(id,name,slug,enabled) VALUES('{S}','fixture','promote-test',false);
      INSERT INTO translation_dictionary_entries(id,source_id,source_lang,target_lang,term,normalized_term,translations,translation_text,enabled)
      VALUES ('{GOOD}','{S}','en','zh','PCB','pcb','[null,7,false,"　"," 电路板 ","走线"]','ignored',false),
      ('{EMPTY}','{S}','en','zh','empty','empty','[]','nonempty shadow',true),
      ('{OBJECT}','{S}','en','zh','object','object','{{"value":"word"}}','nonempty shadow',true),
      ('{SPACE}','{S}','en','zh','space','space','["　","\\t",null,7]','nonempty shadow',true);
      INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',
      '{{"rag_embedding_provider":"openai","rag_embedding_openai":{{"api_key_enc":"","base_url":"http://127.0.0.1:1/v1"}}}}')
      ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;""")
def state():
    return fixture.sql("""SELECT jsonb_build_object(
      'sources',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM translation_dictionary_sources s),
      'entries',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_dictionary_entries e),
      'knowledge',(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),
      'settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a))::text""")
def raw(port,path,body,fields,headers):
    with socket.create_connection(("127.0.0.1",port),timeout=10) as sock:
        request=f"POST {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
        for k,v in headers.items():request+=f"{k}: {v}\r\n".encode()
        for field in fields:request+=field+b"\r\n"
        sock.sendall(request+b"\r\n"+body)
        response=http.client.HTTPResponse(sock)
        try:response.begin()
        except (http.client.RemoteDisconnected,ConnectionResetError):return None,"",None
        data=response.read();media=response.getheader("Content-Type")
        try:value=json.loads(data)
        except ValueError:value=data.decode(errors="replace")
        return response.status,value,media
def exercise(r,c,prefix,headers,gate):
    reset();path=prefix+PATH;before=state();matches=0
    def call(port,body,media="application/json",auth=headers):
        return write.call(port,path,"POST",body,auth,media)
    invalid=[
        ({},422), ({"entry_id":"bad"},422), ({"entry_id":None},422),
        ({"entry_id":123},422), ({"entry_id":MISSING,"status":None},422),
        ({"entry_id":MISSING,"status":False},422),({"entry_id":MISSING,"confidence":None},422),
        ({"entry_id":MISSING,"confidence":"0.8"},422),({"entry_id":MISSING,"confidence":True},422),
        (b'{"entry_id":"'+MISSING.encode()+b'","entry_id":"'+MISSING.encode()+b'"}',422),
        (b'{"entry_id":"'+MISSING.encode()+b'","status":"a","status":"b"}',422),
        (b'{"entry_id":"'+MISSING.encode()+b'","confidence":0,"confidence":1}',422),
        (b'{"entry_id":',400), (b'{"entry_id":"'+MISSING.encode()+b'","confidence":1e999}',400),
        (b"null",422), ([],422), ([MISSING,"approved",0.85,9],400),
    ]
    for body,status in invalid:
        a,b=call(r,body),call(c,body)
        assert a[0]==b[0]==status,(body,a,b,status);matches+=1
        assert state()==before
    expected_gate=(409,{"detail":"conflict: V1 dictionary writes disabled"})
    cases=[
      ({"entry_id":MISSING},404),({"entry_id":MISSING.replace("-","")},404),
      ({"entry_id":"{"+MISSING.upper()+"}"},404),({"entry_id":"urn:uuid:"+MISSING},404),
      ({"entry_id":"URN:UUID:"+MISSING},404),([MISSING],404),([MISSING,"any",0.85],404),
      ({"entry_id":MISSING,"confidence":0},404),({"entry_id":MISSING,"confidence":1},404),
      (b'{"entry_id":"'+MISSING.encode()+b'","unknown":1,"unknown":2}',404),
      ({"entry_id":EMPTY},400),({"entry_id":OBJECT},400),({"entry_id":SPACE},400),
      ({"entry_id":MISSING,"confidence":1.01},400),({"entry_id":GOOD,"confidence":-0.01},400),
    ]
    for body,status in cases:
        a,b=call(r,body),call(c,body)
        if not gate:assert a==b==expected_gate,(body,a,b)
        else:assert a==b and a[0]==status,(body,a,b,status)
        matches+=1;assert state()==before
    # Actual first raw media field, exact extractor semantics including NUL.
    body=json.dumps({"entry_id":MISSING}).encode()
    valid_status=404 if gate else 409
    for fields,status in [
        ([],415),([b"Content-Type: text/plain"],415),([b"Content-Type: application/vnd.test+json"],valid_status),
        ([b"Content-Type: application/json; charset=utf-8"],valid_status),
        ([b"Content-Type: application/json; invalid"],415),
        ([b"Content-Type: application/json\x00x"],415),
        ([b"Content-Type: text/plain",b"Content-Type: application/json"],415),
        ([b"Content-Type: application/json",b"Content-Type: text/plain"],valid_status),
        ([b"Content-Type: application/json",b"Content-Type: application/json\x00x"],415),
    ]:
        a,b=raw(r,path,body,fields,headers),raw(c,path,body,fields,headers)
        if any(b"\x00" in f for f in fields):
            # Hyper refuses raw control before routing; LWS helper refuses
            # it at MIME admission before scheduling DB work.
            assert a[0] in (None,400) and b[0]==415,(fields,a,b)
        else:assert a==b and a[0]==status,(fields,a,b,status)
        matches+=1;assert state()==before
    for port in (r,c):
        assert call(port,{"entry_id":GOOD},auth={})[0]==401
        if not prefix:assert call(port,{"entry_id":GOOD},auth={"x-videoroll-internal-token":"wrong"})[0]==403
    assert state()==before
    if gate:
        # Explicitly no secret in config or minimal fixture environment: Rust
        # openai absence falls back before HTTP. C valid candidate is not success.
        status,data=call(r,{"entry_id":GOOD,"status":"approved","confidence":0.9})
        assert status==200 and "knowledge_item_id" in data,(status,data)
        assert fixture.sql("SELECT count(*) FROM translation_knowledge_items")=="1"
        fixture.sql("DELETE FROM translation_knowledge_items")
        assert state()==before
        for body in ({"entry_id":GOOD}, {"entry_id":GOOD,"status":"","confidence":1},
                     {"entry_id":GOOD,"status":"rejected","confidence":0},[GOOD,"approved",.85]):
            status,data=call(c,body);assert status==200 and "knowledge_item_id" in data,(status,data)
            fixture.sql("DELETE FROM translation_knowledge_items")
            assert state()==before
        # Config intentionally invalid, proves C still stops before attempting
        # to decode/resolve credentials or provider choice.
        fixture.sql("""UPDATE app_settings SET value_json='{"rag_embedding_openai":{"api_key_enc":"not-a-secret-fixture","base_url":"bad://"}}' WHERE key='subtitle.translate'""")
        snap=state();assert call(c,{"entry_id":GOOD})[0]==501 and state()==snap
    else:assert call(c,{"entry_id":GOOD})==expected_gate
    return matches
def contention(port,prefix,headers):
    reset();before=state();label="vr-promote-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN;LOCK TABLE translation_dictionary_entries IN ACCESS EXCLUSIVE MODE;SELECT pg_sleep(60);COMMIT"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    def wait(check):
        end=time.monotonic()+2.5
        while time.monotonic()<end:
            value=check()
            if value:return value
            time.sleep(.025)
        raise AssertionError("isolated read contention timeout")
    try:
        pid=wait(lambda:fixture.sql(f"SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid WHERE a.application_name='{label}' AND l.relation='translation_dictionary_entries'::regclass AND l.mode='AccessExclusiveLock' AND l.granted"))
        with ThreadPoolExecutor(max_workers=1) as pool:
            started=time.monotonic();f=pool.submit(write.call,port,prefix+PATH,"POST",{"entry_id":GOOD},headers)
            wait(lambda:fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT EXISTS (SELECT 1 FROM jsonb_array_elements%')")=='t')
            health_started=time.monotonic();assert read.call(port,"/health",{})[0]==200 and time.monotonic()-health_started<1.5
            assert f.result(timeout=5)[0]==500 and time.monotonic()-started<6
    finally:
        if pid:fixture.sql(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
    assert state()==before
    assert write.call(port,prefix+PATH,"POST",{"entry_id":GOOD},headers)[0]==200
    fixture.sql("DELETE FROM translation_knowledge_items")
    assert state()==before

def main():
    count=0
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-dictionary-promote-") as tmp:
            root=pathlib.Path(tmp)
            for write.gate in ("true","false"):
                instances=[]
                try:
                    for binary in (fixture.RUST,fixture.C):
                        instances.append(fixture.start(binary,root,db));instances.append(read.service(binary,root,db))
                    for ri,ci,prefix,h in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        count+=exercise(instances[ri][2],instances[ci][2],prefix,h,write.gate=="true")
                        if write.gate=="true":contention(instances[ci][2],prefix,h)
                finally:
                    for inst in reversed(instances):fixture.stop(inst)
            print(f"PASS {count} actual paired promote validation/gate/MIME/API/HMAC cases; disabled source/entry eligible, valid no-key C/Rust synthetic row, configured C501 no mutation, no model/network")
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
