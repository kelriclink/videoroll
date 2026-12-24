#!/usr/bin/env python3
"""Exact original realtime login SQL/DTO vs dormant C, private PG Unix socket."""
import argparse
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
import time
from urllib.parse import quote

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_realtime_login_read_fixture"
S=(ROOT/"rust/src/realtime.rs").read_text()
DTO=(ROOT/"rust/src/sau_login_native_v1.rs").read_text()
LOGIN=S[S.index("async fn login_snapshots("):S.index("async fn serve(")].replace("crate::sau_login_native_v1::dto","dto")
DTO=DTO[DTO.index("pub(crate) fn dto("):DTO.index("async fn session(")]
RUST=r'''
use chrono::{DateTime,Utc};
use serde_json::{Value,json};
use sqlx::{Row,postgres::{PgRow,PgConnectOptions,PgPoolOptions}};
use uuid::Uuid;
use std::{env,fs,path::Path,ffi::{c_char,c_uint,CStr},os::unix::fs::{FileTypeExt,MetadataExt}};
#[repr(C)]
struct IfNameIndex{index:c_uint,name:*mut c_char}
unsafe extern "C"{
 fn if_nameindex()->*mut IfNameIndex;
 fn if_freenameindex(list:*mut IfNameIndex);
 fn geteuid()->c_uint;
}
fn private_net()->bool{
 // Unlike inherited sysfs mounts, libc enumerates interfaces in the
 // current network namespace. The terminating record has index 0/name null.
 unsafe{
    let head=if_nameindex();
    if head.is_null(){return false;}
    let mut i=head;let mut count=0;
    let mut valid=true;
    while (*i).index!=0{
        if (*i).name.is_null()||CStr::from_ptr((*i).name).to_bytes()!=b"lo"{valid=false;break;}
        count+=1;i=i.add(1);
    }
    if_freenameindex(head);
    valid&&count==1
 }
}
type AppResult<T>=Result<T,sqlx::Error>;
struct Database{pool:sqlx::PgPool}
struct AppState{db:Database}
'''+DTO+LOGIN+r'''
fn hex(s:&str)->bool{s.len()==32&&s.bytes().all(|c|c.is_ascii_digit()||(b'a'..=b'f').contains(&c))}
async fn run()->Result<Value,()>{
 let root=env::var("VR_REALTIME_LOGIN_READ_FIXTURE_ROOT").map_err(|_|())?;
 let marker=env::var("VR_REALTIME_LOGIN_READ_FIXTURE_MARKER").map_err(|_|())?;
 let pass=env::var("VR_REALTIME_LOGIN_READ_FIXTURE_PASSWORD").map_err(|_|())?;
 let tail=root.strip_prefix("/tmp/vr-realtime-login-read-").ok_or(())?;
 if !(8..=32).contains(&tail.len())||!tail.bytes().all(|c|c.is_ascii_lowercase()||c.is_ascii_digit()||c==b'_')||
    !hex(&marker)||!hex(&pass)||env::vars_os().any(|(k,_)|k.to_string_lossy().starts_with("PG")){return Err(());}
 let path=Path::new(&root);
 let meta=fs::symlink_metadata(path).map_err(|_|())?;
 if !meta.is_dir()||meta.mode()&0o077!=0||meta.uid()!=unsafe{geteuid()}{return Err(());}
 let socket=path.join("pg");
 if !fs::symlink_metadata(&socket).map_err(|_|())?.is_dir()||
    !fs::symlink_metadata(socket.join(".s.PGSQL.5432")).map_err(|_|())?.file_type().is_socket(){return Err(());}
 if !private_net(){return Err(());}
 let opts=PgConnectOptions::new().socket(&socket).username("postgres").password(&pass).database("postgres");
 let pool=PgPoolOptions::new().max_connections(1).connect_with(opts).await.map_err(|_|())?;
 let guard:Option<i32>=sqlx::query_scalar("SELECT 1 FROM realtime_login_read_fixture_marker WHERE marker=$1")
    .bind(marker).fetch_optional(&pool).await.map_err(|_|())?;
 if guard!=Some(1){return Err(());}
 let state=AppState{db:Database{pool}};
 let output=match login_snapshots(&state).await{
    Ok(rows)=>json!({"status":200,"body":rows}),
    Err(_)=>json!({"status":500,"body":null})
 };
 state.db.pool.close().await;
 Ok(output)
}
fn main(){
 let runtime=tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
 match runtime.block_on(run()){
   Ok(value)=>println!("{}",value),
   Err(_)=>std::process::exit(2)
 }
}
'''
FIELDS={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
PRIVATE="synthetic-private-not-a-credential"
CONTAINER="vr-realtime-login-read-"+secrets.token_hex(5)
PASS=secrets.token_hex(16)


def sh(*args):
    return subprocess.check_output(args,text=True).strip()


def sql(q):
    return sh("docker","exec",CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",q)


def literal(v):
    return "'"+str(v).replace("'","''")+"'"


def js(v):
    return literal(json.dumps(v,ensure_ascii=False))+"::jsonb"


def snapshot():
    return sql("SELECT md5(COALESCE(jsonb_agg(to_jsonb(r) ORDER BY id)::text,'[]')) FROM operation_inbox r")


def wire_equal(a,b):
    if type(a) is not type(b):return False
    if isinstance(a,list):return len(a)==len(b) and all(wire_equal(x,y) for x,y in zip(a,b))
    if isinstance(a,dict):return a.keys()==b.keys() and all(wire_equal(a[k],b[k]) for k in a)
    return a==b


def row(n,p,*,req=None,res=None,raw=None,created="2026-01-01T00:00:00Z",finished=None,
        engine="rust-sau-login",status="pending"):
    ident=f"abcdef01-1111-4111-8111-{n:012d}"
    payload={"platform":p,"account_name":"synthetic","browser_url":"/fixture/only","snapshot":PRIVATE}
    if req is not None:payload=req
    end=literal(finished) if finished is not None else "NULL"
    result=raw if raw is not None else js(res) if res is not None else "NULL"
    sql(f"INSERT INTO operation_inbox VALUES('{ident}',{literal(engine)},{literal(status)},"
        f"{js(payload)},{result},{literal(created)},{end})")
    return ident


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--fixture-netns",required=True,action="store_true")
    ap.parse_args()
    links=sh("ip","-o","link","show").splitlines()
    assert len(links)==1 and "lo:" in links[0] and not sh("ip","route","show")
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    keys=("SERDE_JSON","UUID","CHRONO","SQLX","TOKIO")
    created=False
    with tempfile.TemporaryDirectory(prefix="vr-realtime-login-read-") as tmp:
        root=Path(tmp)
        try:
            src=root/"oracle.rs";rust=root/"oracle";src.write_text(RUST)
            subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
                *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in keys],
                "-o",str(rust)],check=True)
            sock=root/"pg";sock.mkdir();sock.chmod(0o777)
            sh("docker","run","-d","--pull=never","--network","none","--name",CONTAINER,
               "-v",str(sock)+":/var/run/postgresql","-e","POSTGRES_PASSWORD="+PASS,"pgvector/pgvector:pg18")
            created=True
            for _ in range(120):
                if subprocess.run(["docker","exec",CONTAINER,"pg_isready","-h","127.0.0.1","-U","postgres"],
                    stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0 and (sock/".s.PGSQL.5432").exists():break
                time.sleep(.25)
            else:raise RuntimeError("private PG unavailable")
            marker=secrets.token_hex(16)
            # Minimal original types used by the exact extracted SELECT/DTO.
            # No accounts, credentials, operation worker or production tables.
            sql(f"""CREATE TABLE operation_inbox(id uuid PRIMARY KEY,runtime_engine text NOT NULL,status text NOT NULL,
                request_json jsonb NOT NULL,result_json jsonb,created_at timestamptz NOT NULL,completed_at timestamptz);
                CREATE TABLE realtime_login_read_fixture_marker(marker text PRIMARY KEY);
                INSERT INTO realtime_login_read_fixture_marker VALUES('{marker}');""")
            url=f"postgresql://postgres:{PASS}@localhost/postgres?host="+quote(str(sock),safe="")
            env={"PATH":os.environ["PATH"],"HOME":str(root),"VR_REALTIME_LOGIN_READ_FIXTURE_ROOT":str(root),
                 "VR_REALTIME_LOGIN_READ_FIXTURE_DATABASE_URL":url,"VR_REALTIME_LOGIN_READ_FIXTURE_MARKER":marker,
                 "VR_REALTIME_LOGIN_READ_FIXTURE_PASSWORD":PASS}
            count=0
            def call(binary,guard=marker):
                nonlocal count
                trace=root/f"trace-{count}";count+=1
                proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect",
                    "-o",str(trace),str(binary)],env={**env,"VR_REALTIME_LOGIN_READ_FIXTURE_MARKER":guard},
                    capture_output=True,text=True,timeout=20)
                lines=trace.read_text().splitlines()
                execs=[l for l in lines if "execve(" in l or "execveat(" in l]
                assert len(execs)==1 and str(binary) in execs[0]
                conns=[l for l in lines if "connect(" in l]
                assert conns and all(("AF_UNIX" in l and f'sun_path="{sock}/.s.PGSQL.5432"' in l) or
                    ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l) for l in conns),(proc.returncode,proc.stderr[-300:],conns)
                if guard!=marker:
                    assert proc.returncode==2 and not proc.stdout
                    return None
                assert proc.returncode==0,(proc.returncode,proc.stderr[-1000:])
                assert PRIVATE not in proc.stdout
                return json.loads(proc.stdout)
            paired_count=0
            def pair(status=200):
                nonlocal paired_count
                before=snapshot()
                a,b=call(rust),call(C)
                assert wire_equal(a,b) and a["status"]==status,(a,b)
                assert snapshot()==before
                if status==200:assert all(set(v)==FIELDS for v in a["body"])
                paired_count+=1
                return a["body"]
            assert pair()==[]
            old=row(1,"douyin",res={"state":"old"},status="completed")
            assert [r["id"] for r in pair()]==[old]
            # Tied timestamps, highest UUID wins; wrong engine and unsupported
            # platform ignored, even if later. Terminal row must be selected.
            row(2,"douyin",raw="'{\"bad\":1e400}'::jsonb")
            latest=row(3,"douyin",status="completed",
                res={"state":"succeeded","message":{"opaque":[1,True,None,"中",18446744073709551615]},
                     "private":PRIVATE},finished="2026-01-02T03:04:05.123456+08:00")
            row(99,"douyin",created="2026-02-01",engine="rust-sau-check")
            row(100,"bilibili",created="2026-02-01")
            x=row(4,"xiaohongshu",req={"platform":"xiaohongshu"},
                res={"state":12,"message":"fixture"},created="2026-01-01T03:00:00.123+03:00")
            k=row(5,"kuaishou",raw="'null'::jsonb",created="2026-01-01T00:00:00.000001Z")
            data=pair()
            assert [r["id"] for r in data]==[latest,x,k]
            assert [r["state"] for r in data]==["succeeded","starting","starting"]
            assert data[0]["finished_at"]=="2026-01-01T19:04:05.123456Z"
            assert data[1]["created_at"]=="2026-01-01T00:00:00.123Z" and data[1]["account_name"] is None
            assert data[2]["created_at"]=="2026-01-01T00:00:00.000001Z" and data[2]["message"] is None
            # Missing platform omitted, then reappearance; no old fallback.
            sql(f"DELETE FROM operation_inbox WHERE id='{x}'")
            assert [r["id"] for r in pair()]==[latest,k]
            row(6,"xiaohongshu",res="scalar",created="2026-01-02")
            assert pair()[1]["state"]=="starting"
            bad=row(7,"douyin",raw="'{\"hidden\":1e400}'::jsonb",created="2026-02-01")
            assert pair(500) is None
            sql(f"DELETE FROM operation_inbox WHERE id='{bad}'")
            assert pair()[0]["id"]==latest
            # Conservative C-only holds: finite noninteger, oversize and
            # expanded-year values need wider qualification than this core.
            held=0
            for raw,date in (("'1.25'::jsonb","2026-02-01"),
                             ("jsonb_build_object('ignored',repeat('x',262145))","2026-02-01"),
                             ("NULL","10000-01-01")):
                bad=row(8,"douyin",raw=raw,created=date)
                before=snapshot()
                assert call(C)=={"status":503,"body":None} and snapshot()==before
                sql(f"DELETE FROM operation_inbox WHERE id='{bad}'");held+=1
            assert pair()[0]["id"]==latest
            before=snapshot()
            assert call(C,"0"*32) is None and call(rust,"0"*32) is None and snapshot()==before
            print(f"PASS {paired_count} actual source-extracted Rust/C login batch reads +{held} conservative holds; latest/terminal/ties/DTO/whole batch, marker/Unix-only, unchanged rows")
        finally:
            if created:subprocess.run(["docker","rm","-f","-v",CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)


if __name__=="__main__":
    main()
