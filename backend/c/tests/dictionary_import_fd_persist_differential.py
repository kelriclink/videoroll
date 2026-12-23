#!/usr/bin/env python3
"""Original Rust HTTP import vs dormant C fd transaction receiver on PG18.

Only disposable DB with a fresh random marker and pre-archived synthetic
files. C never opens an HTTP listener nor archives/deletes a path. The test
driver opens a trusted synthetic fd and supplies actual received size/hash.
"""
import contextlib
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import pathlib
import secrets
import subprocess
import tempfile
import time
from uuid import uuid4
import source_recovery_differential as fixture
import dictionary_import_persist_differential as persist

def archived(root,raw):
    path=root/"dictionary"/"imports"/secrets.token_hex(12)/"raw"
    path.parent.mkdir(parents=True);path.write_bytes(raw);return path
def args(db,root,filename,path,raw,fields,*,sha=None,size=None,mode="none",gate="true"):
    env=dict(persist.env_for(root,db),VR_DICTIONARY_TEST_ONLY="1",VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
    return [str(persist.CORE),"persist-stream",db,persist.MARKER,filename,str(path),json.dumps(fields,ensure_ascii=False),
            str(len(raw) if size is None else size),hashlib.sha256(raw).hexdigest() if sha is None else sha,mode],env
def decode(raw):
    text=raw.decode()
    if text.startswith("ERR:"):
        _,code,message=text.split(":",2)
        return {1:400,5:500,6:409,7:503,8:503}.get(int(code),500),message.strip()
    return 200,json.loads(text)
def c_call(db,root,filename,raw,fields,**kw):
    path=archived(root,raw)
    cmd,env=args(db,root,filename,path,raw,fields,**kw)
    result=decode(subprocess.check_output(cmd,env=env,timeout=45))
    assert path.read_bytes()==raw
    return result
def success_receipt(data,raw,state,root):
    assert data["sha256"]==hashlib.sha256(raw).hexdigest() and data["status"]=="succeeded"
    assert data["parsed"]==data["upserted"]+data["skipped"]
    batch=next(b for b in state["batches"] if b["id"]==data["batch_id"])
    assert batch["source_id"]==data["source_id"] and batch["file_size_bytes"]==len(raw)
    path=pathlib.Path(batch["archive_path"])
    assert path.resolve().is_relative_to((root/"dictionary"/"imports").resolve()) and path.read_bytes()==raw
def sequence(call,root):
    persist.reset();outcomes=[]
    # >2MiB and >16,384 parsed Drafts, but a small max_entries: parser must
    # still finish/validate whole source, parsed count before normalize skip.
    cap=b"word,translation,definition,aliases,collins\n"
    cap+=b"PCB--Trace,A,board,wire|WIRE,1\npcb_trace,B,again,trace,0\n---,discard,,,\nresistor,R,,,\n"
    cap+=b"ignored,"+b"x"*130+b"\n"
    cap+=b"".join(b"extra"+str(i).encode()+b","+b"z"*110+b"\n" for i in range(20000))
    assert len(cap)>2*1024*1024
    full=b"word,translation\n"+b"".join(f"word{i},".encode()+b"q"*2300+b"\n" for i in range(1000))
    assert len(full)>2*1024*1024
    late_cedict=b"a a [p] /good/\n#"+b"x"*(2*1024*1024)+b"\n\xff"
    late_jsonl=b'{"word":"x","translations":[{"word":"a"}]}\n'+b" "*(4*1024*1024)+b"\n"
    ops=[
      ("cap.csv",cap,{"slug":"serial","source_lang":"en","max_entries":"4"},200),
      ("small.csv",b"word,translation\nPCB trace,update\nnew,new\n",
       {"slug":"serial","name":"new","source_lang":"en","priority":"-2","enabled":"false"},200),
      ("repl.csv",b"PCB trace,replaced\nnew,next\n",{"slug":"serial","source_lang":"en","import_mode":"replace","max_entries":"0"},200),
      ("skip.csv",b"a,x\nbad\0term,y\n",{"slug":"skip","max_entries":"1","source_lang":"en"},200),
      ("dict.tsv","trace\t走线\nresistor\t电阻\n".encode(),{"slug":"tsv","source_lang":"en"},200),
      ("dict.tab",b'"a\tb"\t"x\ny"\n',{"slug":"tab"},200),
      ("dict.cedict","電路 电路 [dian4 lu4] /circuit/electricity/\n".encode(),{"slug":"cedict","source_lang":"zh","target_lang":"en"},200),
      ("dict.cc-cedict",b"a a [p] /good/\n",{"slug":"cc","target_lang":"en"},200),
      ("dict.jsonl",b'{"word":"a","translations":[{"word":"x"}],"tags":["A"," a ","B"]}\n{bad\n',{"slug":"jsonl"},200),
      ("dict.wiktextract",b'{"word":"b","translations":[{"word":"y"}]}\n',{"slug":"wikt"},200),
      ("already.cedict",late_cedict,{"slug":"serial","import_mode":"replace","max_entries":"1"},400),
      ("already.jsonl",late_jsonl,{"slug":"serial","import_mode":"replace","max_entries":"1"},400),
      ("bad.csv",b"good,x\nbad\0term,y\n",{"slug":"serial","source_lang":"en","import_mode":"replace"},500),
      ("bad.csv",b"word,translation,tags\nok,x,tag\nbad,y,x\0z",{"slug":"serial","source_lang":"en","import_mode":"replace"},500),
      ("bad.csv",b"ok,x\n",{"slug":"serial","priority":"junk"},400),
      ("full.csv",full,{"slug":"full","dictionary_preset":"ecdict","max_entries":"250000"},200),
      ("empty.csv",b"",{"slug":"empty","import_mode":"replace"},200),
    ]
    for i,(filename,raw,fields,status) in enumerate(ops):
        before=persist.raw_state();archive_count=persist.archive_count(root)
        actual,data=call(filename,raw,fields)
        after=persist.raw_state()
        assert actual==status,(i,status,actual,data)
        assert persist.archive_count(root)==archive_count+1,(i,"archive not retained")
        if status==200:
            success_receipt(data,raw,after,root)
            if i==0:
                assert data["parsed"]==20005 and data["upserted"]==3 and data["skipped"]==20002,data
                ids=persist.entry_ids(after,"serial");assert set(ids)=={"pcb trace","resistor"},ids
                fixture.sql("UPDATE translation_dictionary_entries SET usage_count=9,enabled=FALSE WHERE id="+fixture.literal(ids["pcb trace"])+"::uuid")
                after=persist.raw_state()
            if i==1:
                assert persist.entry_ids(before,"serial")["pcb trace"]==persist.entry_ids(after,"serial")["pcb trace"]
                assert next(x for x in after["entries"] if x["normalized_term"]=="pcb trace")["usage_count"]==9
                assert next(x for x in after["entries"] if x["normalized_term"]=="pcb trace")["enabled"]
            if i==2:
                assert persist.entry_ids(before,"serial")["pcb trace"]!=persist.entry_ids(after,"serial")["pcb trace"]
                assert next(x for x in after["entries"] if x["normalized_term"]=="pcb trace")["usage_count"]==0
                assert set(persist.entry_ids(after,"serial"))=={"pcb trace","new"}
            if i==3:assert data["parsed"]==2 and data["upserted"]==1 and data["skipped"]==1
            if i==15:assert data["full_import"] and data["max_entries"]==0 and data["parsed"]==1000 and data["upserted"]==1000
            view={k:v for k,v in data.items() if k not in ("source_id","batch_id")}
        else:
            assert before==after,(i,"failed import mutated durable state")
            view=None
        outcomes.append((actual,view,persist.normalized(after)))
    # SQL failure after replace and first insert, including deferred COMMIT.
    for deferred in (False,True):
        fixture.sql("""CREATE FUNCTION vr_dict_stream_fail() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.term='explode' THEN RAISE EXCEPTION 'synthetic stream failure'; END IF; RETURN NEW; END $$;
        """+("CREATE CONSTRAINT TRIGGER vr_dict_stream_fail AFTER INSERT ON translation_dictionary_entries DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION vr_dict_stream_fail();"
            if deferred else "CREATE TRIGGER vr_dict_stream_fail BEFORE INSERT ON translation_dictionary_entries FOR EACH ROW EXECUTE FUNCTION vr_dict_stream_fail();"))
        try:
            before=persist.raw_state();old=persist.archive_count(root)
            status,data=call("x.csv",b"fine,x\nexplode,y\n",{"slug":"serial","source_lang":"en","import_mode":"replace"})
            assert status==500,(deferred,status,data)
            assert persist.raw_state()==before and persist.archive_count(root)==old+1
            outcomes.append((status,None,persist.normalized(before)))
        finally:fixture.sql("DROP TRIGGER vr_dict_stream_fail ON translation_dictionary_entries; DROP FUNCTION vr_dict_stream_fail();")
    return outcomes

def wait_for(check,timeout=2.5):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        result=check()
        if result:return result
        time.sleep(.025)
    raise AssertionError("timed out waiting for isolated stream lock")
@contextlib.contextmanager
def advisory_lock(key):
    label="vr-dictionary-stream-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres",
        "-Atq","-v","ON_ERROR_STOP=1","-c",f"BEGIN;SELECT pg_advisory_xact_lock({key});SELECT pg_sleep(60);COMMIT"],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    try:
        pid=wait_for(lambda:fixture.sql(f"""SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid
          WHERE a.application_name='{label}' AND l.locktype='advisory' AND l.granted"""))
        yield
    finally:
        if pid:fixture.sql(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
def waiting():
    return fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'INSERT INTO translation_dictionary_entries%')")=="t"
def cancel_or_change(db,root,mutate):
    # Block the second row in a trigger, proving the first INSERT and replace
    # DELETE already executed inside the transaction when cancellation/change
    # happens. Complete rollback must retain the pre-existing source IDs.
    key=1234567
    fixture.sql(f"""CREATE FUNCTION vr_dict_stream_wait() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.term='hold' THEN PERFORM pg_advisory_xact_lock({key}); END IF; RETURN NEW; END $$;
          CREATE TRIGGER vr_dict_stream_wait BEFORE INSERT ON translation_dictionary_entries FOR EACH ROW EXECUTE FUNCTION vr_dict_stream_wait();""")
    proc=None
    try:
        before=persist.raw_state();raw=b"first,x\nhold,y\nlast,z\n";path=archived(root,raw)
        cmd,env=args(db,root,"cancel.csv",path,raw,{"slug":"serial","source_lang":"en","import_mode":"replace"},
                     mode="none" if mutate else "wait_cancel")
        with advisory_lock(key):
            proc=subprocess.Popen(cmd,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            wait_for(waiting)
            if mutate:
                path.write_bytes(b"!"+raw[1:])
            else:
                proc.stdin.write(b"x");proc.stdin.flush();time.sleep(.1)
        data,stderr=proc.communicate(timeout=10)
        assert proc.returncode==0,stderr
        status,message=decode(data)
        assert status in ((409,503) if mutate else (503,)),(mutate,status,message)
        assert persist.raw_state()==before
        assert path.read_bytes()==(b"!"+raw[1:] if mutate else raw)
    finally:
        if proc and proc.poll() is None:proc.kill();proc.wait()
        fixture.sql("DROP TRIGGER vr_dict_stream_wait ON translation_dictionary_entries; DROP FUNCTION vr_dict_stream_wait();")
def main():
    instance=None
    try:
        db=fixture.initialize()
        fixture.sql("CREATE TABLE vr_dictionary_import_test_marker(token TEXT PRIMARY KEY); INSERT INTO vr_dictionary_import_test_marker VALUES("+fixture.literal(persist.MARKER)+");")
        with tempfile.TemporaryDirectory(prefix="vr-dict-fd-persist-") as tmp:
            root=pathlib.Path(tmp);r=root/"rust";c=root/"c";r.mkdir();c.mkdir()
            persist.gate="true";instance=fixture.start(fixture.RUST,r,db)
            rc=lambda filename,raw,fields:persist.rust_call(instance[2],filename,raw,fields)
            cc=lambda filename,raw,fields:c_call(db,c,filename,raw,fields)
            rust=sequence(rc,r);native=sequence(cc,c)
            assert len(rust)==len(native)
            for i,(a,b) in enumerate(zip(rust,native)):assert a==b,(i,str(a)[:1000],str(b)[:1000])
            # Safety-only internal receipt validation and per-record limit.
            before=persist.raw_state();raw=b"a,x\n"
            for kw,status in [({"sha":"0"*64},409),({"size":len(raw)+1},409),({"mode":"pre_cancel"},503),({"gate":"false"},409)]:
                assert c_call(db,c,"safe.csv",raw,{"slug":"serial","import_mode":"replace"},**kw)[0]==status
                assert persist.raw_state()==before
            assert cc("x.tmx",b"<root/>",{"slug":"serial"})[0]==400
            assert persist.raw_state()==before
            huge=b'first,x\nlate,"'+b"z"*(4*1024*1024)+b'"\n'
            assert cc("x.csv",huge,{"slug":"serial","import_mode":"replace"})[0]==400
            assert persist.raw_state()==before
            cancel_or_change(db,c,False);cancel_or_change(db,c,True)
            # Cross-runtime same source concurrently: original row lock and
            # separate batch receipts, no lost row or source overwrite.
            persist.reset()
            fields={"slug":"concurrent","source_lang":"en","max_entries":"1"}
            large=b"one,x\n"+(b"ignored,"+b"z"*128+b"\n")*16000
            assert len(large)>2*1024*1024
            with ThreadPoolExecutor(max_workers=2) as pool:
                p=pool.submit(rc,"r.csv",large,fields);q=pool.submit(cc,"c.csv",b"two,y\n",fields)
                a,b=p.result(),q.result()
            assert a[0]==b[0]==200,(a,b)
            assert a[1]["source_id"]==b[1]["source_id"] and a[1]["batch_id"]!=b[1]["batch_id"]
            state=persist.raw_state();assert len(state["sources"])==1 and state["sources"][0]["entry_count"]==2
            assert set(persist.entry_ids(state,"concurrent"))=={"one","two"} and len(state["batches"])==2
            persist.normalized(state)
            print(f"PASS {len(rust)} actual Rust HTTP/C fd transaction pairs, >2MiB/20005 Draft cap and full import, archive SHA/size, late parse/SQL/COMMIT rollback, cancel/mutation, gate, mixed runtime concurrency")
    finally:
        if instance:fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
