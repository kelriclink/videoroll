#!/usr/bin/env python3
"""Actual Rust multipart API vs inactive C transaction core on disposable PG18.
C ingress/archive ownership/HTTP auth are intentionally not implemented yet.
The C test driver receives prearchived synthetic bytes; it needs a random
marker table in the disposable DB, and never starts a production listener.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import pathlib
import secrets
import subprocess
import tempfile
from urllib.request import Request,urlopen
from urllib.error import HTTPError

import source_recovery_differential as fixture

CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_DICTIONARY_CORE_TEST",fixture.ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_import_core_test"))
ORIGINAL_ENV=fixture.env_for
MARKER=secrets.token_hex(24)
gate="true"
def env_for(root,db):
    return dict(ORIGINAL_ENV(root,db),SUBTITLE_DICTIONARY_DATA_DIR=str(root/"dictionary"),
                VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
fixture.env_for=env_for

def rust_call(port,filename,raw,fields):
    b="vr-test-"+secrets.token_hex(12)
    body=bytearray()
    # Browser sends file first, config later.
    body.extend(f'--{b}\r\nContent-Disposition: form-data; name="file"; filename="{filename}"\r\nContent-Type: application/octet-stream\r\n\r\n'.encode())
    body.extend(raw);body.extend(b"\r\n")
    for key,value in fields.items():
        body.extend(f'--{b}\r\nContent-Disposition: form-data; name="{key}"\r\n\r\n{value}\r\n'.encode())
    body.extend(f"--{b}--\r\n".encode())
    try:
        response=urlopen(Request(f"http://127.0.0.1:{port}/api/v1/subtitle/dictionaries/import",method="POST",data=body,
            headers={"x-videoroll-v2-internal-token":fixture.TOKEN,"content-type":f"multipart/form-data; boundary={b}"}),timeout=35)
    except HTTPError as e:response=e
    with response:
        return response.status,json.loads(response.read())
def c_call(db,root,filename,raw,fields,*,allow="true",archive=True):
    path=root/"dictionary"/"imports"/secrets.token_hex(12)/"raw"
    if archive:
        path.parent.mkdir(parents=True)
        path.write_bytes(raw)
    env=dict(env_for(root,db),VR_DICTIONARY_TEST_ONLY="1",VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=allow)
    out=subprocess.check_output([str(CORE),"persist",db,MARKER,filename,str(path),json.dumps(fields,ensure_ascii=False)],input=raw,env=env,timeout=40).decode()
    if archive:assert path.read_bytes()==raw
    if out.startswith("ERR:"):
        _,code,message=out.split(":",2)
        # Internal vr_error only, not HTTP routing: invalid arg -> 400,
        # conflict -> 409, SQL/internal -> 500, unavailable -> 503.
        return {1:400,5:500,6:409,7:503,8:503}.get(int(code),500),message.strip()
    return 200,json.loads(out)
def raw_state():
    return json.loads(fixture.sql("""SELECT jsonb_build_object(
      'sources',COALESCE((SELECT jsonb_agg(to_jsonb(s) ORDER BY slug) FROM translation_dictionary_sources s),'[]'),
      'batches',COALESCE((SELECT jsonb_agg(to_jsonb(b) ORDER BY created_at,id) FROM translation_dictionary_import_batches b),'[]'),
      'entries',COALESCE((SELECT jsonb_agg(to_jsonb(e) ORDER BY normalized_term,source_lang,target_lang,domain,id) FROM translation_dictionary_entries e),'[]'))::text"""))
def normalized(state):
    source={x["id"]:x["slug"] for x in state["sources"]}
    # Each serial exercise uses timestamp order for the batch history.
    batches={x["id"]:i for i,x in enumerate(state["batches"])}
    result={}
    for kind,rows in state.items():
        result[kind]=[]
        for x in rows:
            row={k:v for k,v in x.items() if k not in ("id","created_at","updated_at","started_at","finished_at","last_lookup_at","archive_path")}
            if "source_id" in row:row["source_id"]=source[row["source_id"]]
            if "batch_id" in row:row["batch_id"]=batches.get(row["batch_id"])
            if kind=="batches":
                raw=pathlib.Path(x["archive_path"]).read_bytes()
                assert hashlib.sha256(raw).hexdigest()==row["file_sha256"] and len(raw)==row["file_size_bytes"]
            result[kind].append(row)
    result['entries'].sort(key=lambda r:(r['source_id'],r['normalized_term'],r['source_lang'],r['target_lang'],r['domain']))
    return result
def entry_ids(state,slug):
    source=next((r["id"] for r in state["sources"] if r["slug"]==slug),None)
    return {r["normalized_term"]:r["id"] for r in state["entries"] if r["source_id"]==source}
def reset():
    fixture.sql("DELETE FROM translation_dictionary_sources;")
def archive_count(root):
    return sum(p.is_file() for p in (root/"dictionary"/"imports").glob("**/*"))

def run_sequence(call,root):
    reset()
    outputs=[]
    # Actual upsert/replace semantics, duplicate normalized terms, max_entries
    # counted on parsed Draft before normalized-empty skip, usage stays stable.
    ops=[
      ("x.csv","word,translation,definition,aliases,collins,frq,source_lang,tags\n"
       "PCB--Trace,走线,PCB line, Wire | wire | Route,1,3,en,a;A;b\n"
       "pcb_trace,新的走线,description,wire,0,0,en,x\n"
       "---,discard,,,,,en,\nother,另一个,,,,,en,\n",
       {"slug":"serial","source_lang":"en","max_entries":"3","description":"meta"},200),
      ("x.csv","word,translation\nPCB trace,updated\nnew,新增\n",
       {"slug":"serial","name":"New Name","source_lang":"en","domain":"","priority":"-2","enabled":"false"},200),
      ("x.csv","word,translation\nPCB trace,replace\nnew,新增\n",
       {"slug":"serial","source_lang":"en","import_mode":"replace","max_entries":"0"},200),
      ("x.csv","",{"slug":"empty","import_mode":"replace"},200),
      ("x.tsv","a\t译文\nb\t译文2\n",{"slug":"tsv"},200),
      ("x.tab","a\t译文\n",{"slug":"tab"},200),
      ("x.csv","term,translation\nＡ,甲\nΣ,乙\nΟΣ,丙\n",
       {"slug":"preset","dictionary_preset":"ecdict","format_name":"unknown","full_import":"false"},200),
      ("x.cedict","電路 电路 [dian4 lu4] /circuit/electricity/\n",{"slug":"cedict","format_name":"cc-cedict","source_lang":"zh","target_lang":"en"},200),
      ("x.jsonl",'{"word":"a","translations":[{"word":"译文"}],"tags":["X"," x ","Y"]}\n{broken\n',
       {"slug":"jsonl","source_lang":"en","target_lang":"zh"},200),
      ("x.tmx",'<tmx><tu><tuv xml:lang="en"><seg>Trace</seg></tuv><tuv xml:lang="zh"><seg>走线</seg></tuv></tu></tmx>',
       {"slug":"tmx","source_lang":"en"},200),
      ("x.tbx",'<tbx><conceptEntry><langSet xml:lang="en"><term>Trace</term><term>Wire</term></langSet><langSet xml:lang="zh"><term>走线</term></langSet></conceptEntry></tbx>',
       {"slug":"tbx","source_lang":"en"},200),
      ("x.csv","term,translation,aliases,tags\nlong,\""+("🦀"*240)+"A;"+("🦀"*240)+"B\",a;A,x;X\n",
       {"slug":"truncated","source_lang":"en"},200),
      ("x.csv","a,b\n",{"slug":"serial","format_name":"unknown","import_mode":"replace"},400),
      ("x.csv","a,b\n",{"slug":"serial","priority":"junk"},400),
      ("x.cedict",b"a a [p] /good/\n\xff",{"slug":"serial","format_name":"cedict","import_mode":"replace"},400),
      ("x.tmx",b"<bad>",{"slug":"serial","import_mode":"replace"},400),
      ("x.csv",b"word,translation\nok,x\nbad\0value,y",{"slug":"serial","source_lang":"en","import_mode":"replace"},500),
      ("x.csv",b"word,translation\nok,x\nbad,y\0z",{"slug":"serial","source_lang":"en","import_mode":"replace"},500),
      ("x.csv",b"word,translation,tags\nok,x,tag\nbad,y,x\0z",{"slug":"serial","source_lang":"en","import_mode":"replace"},500),
      ("x.csv","ok,a\nbad,b\n",{"slug":"serial","source_lang":"language-that-is-too-long","import_mode":"replace"},500),
    ]
    for i,(filename,raw,fields,status) in enumerate(ops):
        if isinstance(raw,str):raw=raw.encode()
        before=raw_state();count=archive_count(root)
        actual,data=call(filename,raw,fields)
        after=raw_state()
        assert actual==status,(i,actual,status,data)
        # Rust retains validated (received) archive even when config/SQL/parse
        # fail; C test has prearchived the same bytes and core never deletes.
        assert archive_count(root)==count+1,(i,count,archive_count(root))
        if actual==200:
            assert data["sha256"]==hashlib.sha256(raw).hexdigest()
            assert data["status"]=="succeeded" and data["upserted"]+data["skipped"]==data["parsed"]
            assert any(b["id"]==data["batch_id"] and b["source_id"]==data["source_id"] for b in after["batches"])
            if i==0:
                ids=entry_ids(after,"serial")
                assert set(ids)=={"pcb trace"},ids
                fixture.sql("UPDATE translation_dictionary_entries SET enabled=FALSE,usage_count=9 WHERE id="+fixture.literal(ids["pcb trace"])+"::uuid")
                after=raw_state()
            if i==1:
                assert entry_ids(before,"serial")["pcb trace"]==entry_ids(after,"serial")["pcb trace"]
                assert next(r for r in after["entries"] if r["normalized_term"]=="pcb trace")["usage_count"]==9
                assert next(r for r in after["entries"] if r["normalized_term"]=="pcb trace")["enabled"]
            if fields["slug"]=="truncated":
                row=next(r for r in after["entries"] if r["normalized_term"]=="long")
                assert len(row["translations"])==1 and row["translation_text"]=="🦀"*240
            if i==2:
                assert entry_ids(before,"serial")["pcb trace"]!=entry_ids(after,"serial")["pcb trace"]
                assert next(r for r in after["entries"] if r["normalized_term"]=="pcb trace")["usage_count"]==0
            result={k:v for k,v in data.items() if k not in ("source_id","batch_id")}
        else:
            assert before==after,(i,"failure changed source/batch/entries",before,after)
            result=None
        outputs.append((actual,result,normalized(after)))
    # Force an SQL error after earlier replace/delete and entry upsert.
    # Deferred commit trigger tests atomic rollback through transaction COMMIT.
    for deferred in (False,True):
        fixture.sql("""CREATE FUNCTION vr_dict_fail() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.term='explode' THEN RAISE EXCEPTION 'fixture dictionary error'; END IF; RETURN NEW; END $$;
        """+("CREATE CONSTRAINT TRIGGER vr_dict_fail AFTER INSERT ON translation_dictionary_entries DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION vr_dict_fail();"
            if deferred else "CREATE TRIGGER vr_dict_fail BEFORE INSERT ON translation_dictionary_entries FOR EACH ROW EXECUTE FUNCTION vr_dict_fail();"))
        try:
            before=raw_state();count=archive_count(root)
            result=call("x.csv",b"word,translation\nfine,x\nexplode,y\n",{"slug":"serial","source_lang":"en","import_mode":"replace"})
            after=raw_state()
            assert result[0]==500,(deferred,result)
            assert before==after and archive_count(root)==count+1
            outputs.append((500,None,normalized(after)))
        finally:
            fixture.sql("DROP TRIGGER vr_dict_fail ON translation_dictionary_entries; DROP FUNCTION vr_dict_fail();")
    return outputs

def main():
    instance=None
    global gate
    try:
        db=fixture.initialize()
        fixture.sql("CREATE TABLE vr_dictionary_import_test_marker(token TEXT PRIMARY KEY); INSERT INTO vr_dictionary_import_test_marker VALUES("+fixture.literal(MARKER)+");")
        with tempfile.TemporaryDirectory(prefix="vr-dictionary-persist-") as directory:
            root=pathlib.Path(directory);rs=root/"rust";c=root/"c";rs.mkdir();c.mkdir()
            gate="true";instance=fixture.start(fixture.RUST,rs,db)
            rcall=lambda filename,raw,fields:rust_call(instance[2],filename,raw,fields)
            ccall=lambda filename,raw,fields:c_call(db,c,filename,raw,fields)
            rust=run_sequence(rcall,rs)
            native=run_sequence(ccall,c)
            assert len(rust)==len(native)
            for i,(r,n) in enumerate(zip(rust,native)):
                assert r==n,(i,r,n)
            # Cross-runtime actual simultaneous upsert of one source.
            reset()
            fields={"slug":"concurrent","source_lang":"en"}
            with ThreadPoolExecutor(max_workers=2) as pool:
                r=pool.submit(rcall,"r.csv",b"one,x\n",fields)
                n=pool.submit(ccall,"c.csv",b"two,y\n",fields)
                r,n=r.result(),n.result()
            assert r[0]==n[0]==200,(r,n)
            assert r[1]["source_id"]==n[1]["source_id"] and r[1]["batch_id"]!=n[1]["batch_id"]
            state=raw_state()
            assert len(state["sources"])==1 and state["sources"][0]["entry_count"]==2 and len(state["entries"])==len(state["batches"])==2
            normalized(state)
            # Internal opt-in gate before config or DB mutation, no path work.
            before=raw_state();count=archive_count(c)
            assert c_call(db,c,"bad.zz",b"bad",{},allow="false",archive=False)[0]==409
            assert raw_state()==before and archive_count(c)==count
            fixture.stop(instance);instance=None
            gate="false";instance=fixture.start(fixture.RUST,rs,db)
            count=archive_count(rs)
            assert rust_call(instance[2],"bad.zz",b"bad",{})[0]==409
            assert raw_state()==before and archive_count(rs)==count
            print(f"PASS {len(rust)} actual Rust API/C transaction pairs incl all format families, counters, archive receipts, SQL/deferred COMMIT rollback, stable IDs and mixed runtime concurrency, disabled gate")
    finally:
        if instance:fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
