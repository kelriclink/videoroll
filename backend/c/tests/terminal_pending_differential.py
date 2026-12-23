#!/usr/bin/env python3
"""Exact extracted Rust pending_identity + original SQL snapshot oracle. No GC."""
import json, hashlib, os, pathlib, subprocess, tempfile, re
from uuid import uuid4
import source_recovery_differential as f
CORE=f.C.parent/"vr_terminal_pending_core_test"
SOURCE=(f.ROOT/"rust/src/maintenance_terminal_storage_v1.rs").read_text()
STORAGE=(f.ROOT/"rust/src/storage.rs").read_text()
PREFIX="storage.pending_delete."
NOW=1798761600
def setting(key,bucket="filesystem"):
    return PREFIX+hashlib.sha256(((bucket or "")+"\0"+key).encode()).hexdigest()
def oracle(root):
    p=root/"oracle";p.mkdir();(p/"src").mkdir()
    (p/"Cargo.toml").write_text('[package]\nname="vr-terminal-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nchrono="=0.4.45"\nuuid="=1.29.3"\nsha2="=0.10.9"\nhex="=0.4.3"\nserde_json="=1.0.154"\n')
    resource=SOURCE[SOURCE.index("fn resource_key("):SOURCE.index("\nfn walk(")]
    identity=SOURCE[SOURCE.index("fn pending_identity("):SOURCE.index("\n/// Retry the original durable pending-delete")]
    identity=identity.replace("Utc::now()",f"DateTime::<Utc>::from_timestamp({NOW},0).unwrap()")
    checked=STORAGE[STORAGE.index("    pub fn checked_key("):STORAGE.index("    /// Verify all existing ancestors")]
    (p/"src/main.rs").write_text('''use chrono::{DateTime,Utc};
use uuid::Uuid;use sha2::{Digest,Sha256};use serde_json::Value;use std::path::{Path,Component};
struct AppError;impl AppError { #[allow(non_snake_case)] fn Invalid(_:String)->Self{Self} }
type AppResult<T>=Result<T,AppError>;struct AssetRegistry;
const PREFIXES:[&str;7]=["raw","final","sub","work","log","meta","dub"];
impl AssetRegistry {'''+checked+'}\n'+resource+identity+'''
fn main(){let a:Vec<_>=std::env::args().collect();let value:Value=serde_json::from_str(&a[2]).unwrap();
println!("{}",pending_identity(&a[1],&value).map(|v|v.0.to_string()).unwrap_or("-".into()));}
''')
    env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
    subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
    binary=p/"target/debug/vr-terminal-oracle"
    u="12345678-1234-5678-9abc-123456789abc";base=f"raw/{u}/file"
    def pair(key=base,bucket="filesystem",stamp="2020-01-01T00:00:00Z",bad=False,missing=False):
        s=setting(key,bucket if isinstance(bucket,str) else "")
        v={"storage_key":key,"requested_at":stamp,"bucket":bucket}
        if missing:del v["bucket"]
        if bad:s=PREFIX+"0"*64
        return s,v
    cases=[pair(bucket=b) for b in ("filesystem",None,"","other",True,{},["filesystem"])]
    cases += [pair(missing=True),pair(bad=True)]
    for stamp in ("2027-01-01T00:00:00Z","2027-01-01T00:00:00.000000001Z","2026-12-31T23:59:60Z","2026-12-31T23:59:59.999999999999Z","0000-01-01t00:00:00z","2099-01-01T00:00:00Z","2020-02-30T00:00:00Z","2020-01-01 00:00:00−01:00","2020-01-01T24:00:00Z",None,123):
        cases.append(pair(stamp=stamp))
    for owner in (u,u.upper(),u.replace("-",""),"{"+u+"}","urn:uuid:"+u,"URN:UUID:"+u,"x","0"*36):
        cases.append(pair(key=f"raw/{owner}/file"))
    for k in (f"v2/raw/{u}/file",f"other/{u}/file",f"raw/{u}",f"raw/{u}/",f"/raw/{u}/a",f"raw/{u}/../a",f"raw/{u}/a//b",f"raw/{u}/a\\b",f"raw/{u}/a\u0000b",f"raw/{u}/a\u0085b",f"raw/{u}/文件",f"raw/{u}/"+("a"*982),f"raw/{u}/"+("a"*983),""):
        cases.append(pair(key=k))
    for kind in ("raw","final","sub","work","log","meta","dub"):
        cases.append(pair(key=f"{kind}/{u}/file"))
    for key,v in cases:
        raw=json.dumps(v,ensure_ascii=False)
        a=subprocess.check_output([str(binary),key,raw],text=True).strip()
        b=subprocess.check_output([str(CORE),"identity",key,raw],text=True).strip()
        assert a==b,(v,a,b)
    print("PASS",len(cases),"exact extracted Rust pending_identity cases with actual chrono/uuid/sha2",flush=True)
def query_source(sql,task):
    return f.sql(sql.replace("$1",f"'{task}'::uuid"))=="t"
def postgres():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-terminal-read-") as temp:
        root=pathlib.Path(temp);expected=[];fixtures=[]
        pub=re.search(r'Ok\(sqlx::query_scalar\(r#"(.*?)"#\)',STORAGE,re.S).group(1)
        busy=re.search(r'let busy:bool=sqlx::query_scalar\(r#"(.*?)"#\)',SOURCE,re.S).group(1)
        refs=re.search(r'"SELECT EXISTS\(SELECT 1 FROM assets WHERE storage_key=\$1\)\s+OR EXISTS\(SELECT 1 FROM subtitles WHERE storage_key=\$1\).*?storage_object_refs WHERE storage_key=\$1\)"',SOURCE,re.S).group(0)[1:-1]
        def task(status="failed",stopped=None):
            t=str(uuid4());f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,stopped_status) VALUES('{t}','local','own','{status}',"+(f"'{stopped}'" if stopped else "NULL")+")")
            return t
        def queue(t,reason,key=None,bucket="filesystem",due=True,invalid=False):
            key=key or f"raw/{t}/case-{len(fixtures)}"
            v={"storage_key":key,"bucket":bucket,"requested_at":"2020-01-01T00:00:00Z","opaque":{"private":"do not project"}}
            sid=setting(key,bucket)
            if invalid:sid=PREFIX+hashlib.sha256(("bad"+key).encode()).hexdigest()
            age=600-len(fixtures) if due else 0
            f.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{sid}',{f.literal(json.dumps(v,ensure_ascii=False))}::jsonb,7,now()-interval '{age} seconds')")
            path=root/f"canary-{len(fixtures)}";path.write_bytes(b"untouched");fixtures.append(path)
            if due:expected.append(reason)
            return key,sid
        def actual(task,key):
            state=f.sql(f"SELECT status::text||':'||(stopped_status IS NOT NULL)::text FROM tasks WHERE id='{task}'")
            if not state:return 1
            if state not in ("published:false","published:true","failed:false","failed:true","canceled:false"):return 2
            if query_source(pub,task) or query_source(busy,task):return 3
            if f.sql(refs.replace("$1",f.literal(key)))=="t":return 4
            return 5
        def verify(t,reason,key=None,bucket="filesystem"):
            k,sid=queue(t,reason,key,bucket)
            assert actual(t,k)==reason,(t,k,reason,actual(t,k))
            return sid,k
        idle=task();verify(idle,5)
        verify(task("published"),5)
        verify(task("canceled"),5)
        verify(task("canceled","created"),2)
        verify(task("created"),2)
        verify(str(uuid4()),1)
        t=task();f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status) VALUES('{uuid4()}','{t}','queued')");verify(t,3)
        t=task();f.sql(f"INSERT INTO render_jobs(id,task_id,status) VALUES('{uuid4()}','{t}','running')");verify(t,3)
        t=task();f.sql(f"INSERT INTO dubbing_jobs(id,task_id,status,request_json,updated_at) VALUES('{uuid4()}','{t}','paused','{{}}',now()-interval '9 days')");verify(t,3)
        t=task();f.sql(f"INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state) VALUES('{uuid4()}','{t}','hatchet','fixture','unknown')");verify(t,3)
        t=task();f.sql(f"INSERT INTO operation_inbox(id,operation_key,task_id,runtime_engine,status) VALUES('{uuid4()}','fixture:{t}','{t}','python','accepted')");verify(t,3)
        t=task();f.sql(f"INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage) VALUES('{uuid4()}','{t}','paused',1,'download')");verify(t,3)
        t=task();f.sql(f"""INSERT INTO publish_jobs(id,task_id,platform,state,response_json) VALUES('{uuid4()}','{t}','bilibili','submitted','{{"runtime":"rust","receipt_verified":false}}')""");verify(t,3)
        t=task();f.sql(f"""INSERT INTO publish_jobs(id,task_id,platform,state,response_json,external_id) VALUES('{uuid4()}','{t}','bilibili','submitted','{{"runtime":"rust","receipt_verified":false}}','synthetic-receipt')""");verify(t,5)
        t=task();asset=str(uuid4());f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{asset}','{t}','video_raw','raw/{t}/playout'); INSERT INTO playout_asset_links(id,task_id,asset_id) VALUES('{uuid4()}','{t}','{asset}')");verify(t,3)
        t=task();k=f"raw/{t}/owned";f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','video_raw','{k}')");verify(t,4,k)
        t=task();k=f"raw/{t}/other";f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{idle}','video_raw','{k}')");verify(t,4,k)
        t=task();k=f"sub/{t}/sub";f.sql(f"INSERT INTO subtitles(id,task_id,version,format,language,storage_key) VALUES('{uuid4()}','{t}',1,'srt','zh','{k}')");verify(t,4,k)
        t=task();k=f"raw/{t}/registry";f.sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{k}','{'a'*64}',5,'live',now())");verify(t,4,k)
        verify(task(),5,bucket=None)
        queue(task(),0,invalid=True)
        queue(task(),0,key=f"v2/raw/{idle}/native")
        queue(task(),5,due=False)
        env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
        snapshot=lambda:f.sql("SELECT md5(COALESCE(string_agg(to_jsonb(s)::text,',' ORDER BY key),'')) FROM app_settings s")
        f.sql("INSERT INTO app_settings(key,value_json,updated_at) VALUES('storage.pending_delete.large',jsonb_build_object('storage_key','bad','requested_at',repeat('x',2097152),'opaque',jsonb_build_object('large',repeat('q',2097152))),now()-interval '310 seconds')")
        expected.append(0)
        before=snapshot()
        def run(limit,enabled="true"):
            output=subprocess.check_output([str(CORE),str(limit)],text=True,env=dict(env,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=enabled),timeout=30).strip()
            return list(map(int,output.split(","))) if output else []
        assert run(200)==expected,(run(200),expected)
        assert run(0)==expected[:1] and run(3)==expected[:3] and run(-9)==expected[:1]
        assert run(200,"false")==[] and run(200,"TRUE")==[]
        assert snapshot()==before and all(p.read_bytes()==b"untouched" for p in fixtures)
        f.sql("INSERT INTO app_settings(key,value_json,updated_at) SELECT 'storage.pending_delete.bulk-'||lpad(i::text,3,'0'),'{}'::jsonb,now()-interval '301 seconds' FROM generate_series(1,205) AS i")
        before=snapshot()
        capped=run(999)
        assert len(capped)==200 and capped[:len(expected)]==expected and all(v==0 for v in capped[len(expected):])
        assert snapshot()==before
        print("PASS 205 overflow rows capped at 200 and 4 MiB malformed ledger safely retained",flush=True)
        print("PASS",len(expected),"isolated original SQL oracle ordered due projection, gates, cap and no row/file mutation",flush=True)
        # prove snapshot not durable: subsequent active ownership/refs change classification.
        f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status) VALUES('{uuid4()}','{idle}','queued')")
        assert run(1)==[3]
        print("PASS fresh reread observes admission; no deletion authorization",flush=True)
if __name__=="__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-terminal-oracle-") as temp:oracle(pathlib.Path(temp))
        postgres()
    finally:
        subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
