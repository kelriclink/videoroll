#!/usr/bin/env python3
"""Synthetic no-op rebuild: private Unix-only disposable PG, no model
or live API, no C writes. Actual original config/loop fragments with
hard trap replacing all embedding/update work.
"""
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import tempfile
import time

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_knowledge_rebuild_noop_fixture_test"
SRC=(REPO/"rust/src/subtitle_knowledge_rebuild_v1.rs").read_text()
INFER=(REPO/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
SETTINGS=(REPO/"rust/src/subtitle_translate_settings_v1.rs").read_text()
PROVIDERS=(REPO/"rust/src/subtitle_providers_v1.rs").read_text()
VIEW=SETTINGS[SETTINGS.index("fn defaults()"):SETTINGS.index("fn int_bounds(")]
NORMALIZE=PROVIDERS[PROVIDERS.index("pub(crate) fn normalize_openai_url("):]
NORMALIZE=NORMALIZE[:NORMALIZE.index("\n}",0)+2]
LOAD=INFER[INFER.index("    let cfg = crate::subtitle_translate_settings_v1::view"):INFER.index("    let openai = raw.get(")]
TEXT=INFER[INFER.index("pub fn embed_text("):INFER.index("pub fn hash_text(")]
KEY=INFER[INFER.index("pub fn model_key("):INFER.index("pub async fn embed(")]
INIT=SRC[SRC.index("    let mut updated ="):SRC.index("    let mut tx =")]
LOOP=SRC[SRC.index("    for row in rows {"):SRC.index("        let result = embedding::embed(")]
assert "embedding::embed(" not in LOOP and "UPDATE " not in LOOP and LOOP.count("embedding::embed_text(")==1
RECEIPT=SRC[SRC.index('        json!({"total":total,'):SRC.index("\n    ))",SRC.index('        json!({"total":total,'))]
QUERY=SRC[SRC.index('"SELECT id,item_type,term,translation,domain,aliases,title,content,description'):SRC.index('",',SRC.index('"SELECT id,item_type,term,translation,domain,aliases,title,content,description'))][1:]
assert "LIMIT $3" in QUERY and "WHERE ($1::text IS NULL OR item_type=$1)" in QUERY
ORACLE=r'''
#![allow(dead_code,unused_mut)]
use serde_json::{Value,json};
use std::io::Read;
mod providers{
''' + NORMALIZE + r'''
}
mod subtitle_translate_settings_v1{
use crate::providers;
use serde_json::{Value,json};
''' + VIEW + r'''
}
mod embedding{
pub struct Settings{pub provider:String,pub model:String,pub dimensions:usize}
''' + TEXT + KEY + r'''
}
struct Knowledge{id:String,item_type:String,term:String,translation:String,domain:String,aliases:Value,title:String,content:String,description:String}
fn run(raw:Value,input:&Value)->Result<Value,&'static str>{
''' + LOAD + r'''
 if provider!="local"{return Err("HOLD_CONFIG");}
 let config=embedding::Settings{provider,model,dimensions};
 let model=embedding::model_key(&config);
 let rows:Vec<Knowledge>=input.as_array().ok_or("HOLD")?.iter().map(|r|{
   let s=|k:&str|r[k].as_str().map(str::to_owned).ok_or("HOLD");
   Ok(Knowledge{id:s("id")?,item_type:s("item_type")?,term:s("term")?,translation:s("translation")?,
     domain:s("domain")?,aliases:r["aliases"].clone(),title:s("title")?,content:s("content")?,description:s("description")?})
 }).collect::<Result<_,&str>>()?;
''' + INIT + LOOP + r'''
        return Err("MODEL_OR_UPDATE_TRAP");
    }
    Ok(
''' + RECEIPT + r'''
    )
}
fn main(){
 let mut buf=String::new();std::io::stdin().read_to_string(&mut buf).unwrap();
 match serde_json::from_str::<Value>(&buf){
  Ok(v)=>match run(v["settings"].clone(),&v["rows"]){
   Ok(out)=>println!("200 {}",out),Err(e)=>println!("{}",e)
  },Err(_)=>println!("HOLD")
 }
}
'''
assert "embedding::embed(" not in ORACLE and "UPDATE " not in ORACLE
CONTAINER="vr-knowledge-noop-"+secrets.token_hex(6)
def docker(*args,**kw):
    return subprocess.check_output(["docker",*args],text=True,timeout=20,**kw).strip()
def sql(q):
    return docker("exec",CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",q)
def lit(v):
    return "NULL" if v is None else "'"+v.replace("'","''")+"'"
def setting(raw):
    sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',"+lit(raw)+"::jsonb)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
def local(**kwargs):
    setting(json.dumps({"rag_embedding_provider":"local",**kwargs},ensure_ascii=False))
def fingerprint():
    return sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),"
        "(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),"
        "(SELECT jsonb_agg(to_jsonb(m)) FROM vr_knowledge_rebuild_fixture m))::text)")
def oracle_payload(item,status,limit):
    raw=sql("SELECT COALESCE((SELECT value_json::text FROM app_settings WHERE key='subtitle.translate'),'null')")
    rows=sql("PREPARE vr_pick(text,text,bigint) AS SELECT COALESCE(json_agg(to_jsonb(q)),'[]')::text FROM ("+QUERY+
        ") q; EXECUTE vr_pick("+lit(item)+","+lit(status if status else None)+","+str(limit)+"); DEALLOCATE vr_pick")
    return '{"settings":'+raw+',"rows":'+rows+'}'
def compile_oracle(top):
    serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    (top/"translate_defaults_v1.json").write_bytes((REPO/"rust/src/translate_defaults_v1.json").read_bytes())
    source=top/"oracle.rs";source.write_text(ORACLE);rust=top/"oracle"
    subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={serde}",
        "-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
    return rust
def main():
    created=False
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-rebuild-",dir="/tmp") as tmp:
        top=Path(tmp);sock=top/"socket";sock.mkdir(mode=0o700)
        rust=compile_oracle(top);marker=secrets.token_hex(16)
        env={k:v for k,v in os.environ.items() if not k.startswith("PG")}
        env.update(VR_KNOWLEDGE_REBUILD_TEST_SOCKET=str(sock),VR_KNOWLEDGE_REBUILD_TEST_MARKER=marker)
        def call(item=None,status=None,limit=1000,*args,custom_env=None):
            return subprocess.check_output([str(C),str(sock),marker,item if item is not None else "-",
                status if status is not None else "-",str(limit),*args],env=custom_env or env,text=True,timeout=10).strip()
        def pair(item=None,status=None,limit=1000,expect="200",conservative=False):
            before=fingerprint()
            original=subprocess.check_output([str(rust)],input=oracle_payload(item,status,limit),text=True,timeout=5).strip()
            actual=call(item,status,limit)
            assert actual.startswith(expect),(item,status,limit,actual,original,expect)
            if expect=="200":
                assert original.startswith("200 ") and json.loads(actual[4:])==json.loads(original[4:]),(actual,original)
            elif not conservative:assert original.startswith(("MODEL_OR_UPDATE_TRAP","HOLD")),(actual,original)
            assert fingerprint()==before
            return actual
        try:
            docker("run","-d","--pull=never","--network=none","--name",CONTAINER,
                "--mount",f"type=bind,src={sock},dst=/var/run/postgresql",
                "-e","POSTGRES_HOST_AUTH_METHOD=trust","pgvector/pgvector:pg18",
                "postgres","-c","listen_addresses=","-c","unix_socket_permissions=0777")
            created=True
            info=json.loads(docker("inspect",CONTAINER))[0]
            assert info["HostConfig"]["NetworkMode"]=="none" and not info["HostConfig"]["PortBindings"]
            for _ in range(160):
                logs=subprocess.run(["docker","logs",CONTAINER],capture_output=True,text=True,check=True)
                if "PostgreSQL init process complete" in (logs.stdout+logs.stderr) and subprocess.run(
                    ["docker","exec",CONTAINER,"pg_isready","-h","/var/run/postgresql","-U","postgres"],
                    stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0 and (sock/".s.PGSQL.5432").exists():
                    break
                time.sleep(.25)
            else:raise AssertionError("isolated Unix PostgreSQL not ready")
            assert sql("SHOW listen_addresses")==""
            schema=(REPO/"rust/tests/bootstrap_legacy_for_integration.sql").read_text()
            start=schema.index("CREATE TABLE IF NOT EXISTS translation_knowledge_items (")
            end=schema.index("\n);",start)+3
            sql("CREATE EXTENSION vector; CREATE TABLE app_settings(key text PRIMARY KEY,value_json jsonb NOT NULL);"
                +schema[start:end]+"CREATE TABLE vr_knowledge_rebuild_fixture(marker text NOT NULL);"
                "INSERT INTO vr_knowledge_rebuild_fixture VALUES("+lit(marker)+")")
            # Connection safety: missing gate and PG override both fail before connect.
            args=[str(C),str(sock),marker,"-","-","1000"]
            assert subprocess.run(args,env={},capture_output=True).returncode==2
            assert subprocess.run(args,env=dict(env,PGHOST="bad.invalid"),capture_output=True).returncode==2
            wrong="0"*32 if marker!="0"*32 else "1"*32
            blocked=subprocess.check_output([str(C),str(sock),wrong,"-","-","1000"],
                env=dict(env,VR_KNOWLEDGE_REBUILD_TEST_MARKER=wrong),text=True,timeout=10).strip()
            assert blocked=="500"
            local();pair();pair(status="");pair(item="term")
            for model,dims in [("",0),(" \u3000 ",4097),(" synthetic-model ",-2),("x",3.5),("x",32),("x",9223372036854775808)]:
                local(rag_embedding_model=model,rag_embedding_dimensions=dims);pair()
            local(rag_embedding_model="safe-synthetic",rag_embedding_dimensions=32)
            sql("INSERT INTO translation_knowledge_items(id,item_type,term,translation,domain,aliases,title,content,description,status,created_at)"
                " VALUES('00000000-0000-4000-8000-000000000001','','legacy:','\u3000','',"+lit('[false,{"x":1}," \u3000 ","first","last:\u202f"]')+
                "::jsonb,'title:','  ','desc:\u0085','legacy','2026-01-01T00:00:00Z'),"
                " ('00000000-0000-4000-8000-000000000002','term','synthetic term','','','[]','','','','approved','2026-01-02T00:00:00Z')")
            pair(status="legacy");pair(limit=1);pair(status="",limit=1);pair(item="document")
            pair(item="term",expect="501");pair(limit=2,expect="501");pair(status="approved",expect="501")
            sql("UPDATE translation_knowledge_items SET aliases='[1,false,\" \u3000 \"]' WHERE status='legacy'")
            pair(status="legacy")
            sql("UPDATE translation_knowledge_items SET aliases='[\"colon:\",\"last\"]' WHERE status='legacy'")
            pair(status="legacy",expect="501")
            sql("UPDATE translation_knowledge_items SET aliases="+lit('{"ignored":1e309}')+"::jsonb WHERE status='legacy'")
            pair(status="legacy",expect="501")
            sql("UPDATE translation_knowledge_items SET aliases=jsonb_build_array(repeat('x',65537)||':') WHERE status='legacy'")
            pair(status="legacy",expect="501",conservative=True)
            sql("UPDATE translation_knowledge_items SET aliases='{}' WHERE status='legacy'")
            pair(status="legacy")
            setting('{"rag_embedding_provider":"local","ignored":1e309}');pair(status="legacy",expect="501")
            setting('{"rag_embedding_provider":"openai"}');pair(status="legacy",expect="501")
            local();before=fingerprint()
            assert call(None,None,1000,"cancel")=="503" and fingerprint()==before
            lock=subprocess.Popen(["docker","exec",CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                "BEGIN; LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(3); ROLLBACK"],stdout=subprocess.DEVNULL)
            try:
                for _ in range(60):
                    if sql("SELECT EXISTS(SELECT 1 FROM pg_locks WHERE relation='app_settings'::regclass AND mode='AccessExclusiveLock' AND granted)")=="t":break
                    time.sleep(.03)
                else:raise AssertionError("fixture lock absent")
                assert call(status="legacy")=="500"
            finally:assert lock.wait(timeout=8)==0
            assert fingerprint()==before
            pair(status="legacy")
            print("PASS private Unix-only original Rust source no-op/skip receipt, filter/order/model/dims, trap holds, config/alias caps, lock/cancel and fingerprints")
        finally:
            if created:docker("rm","-f","-v",CONTAINER)
if __name__=="__main__":main()
