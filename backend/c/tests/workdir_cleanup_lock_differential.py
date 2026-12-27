"""Shared workdir cleanup lease parity. Actual Rust and C endpoints use a
dedicated empty root. Disposable PG18. No real workdir or production DB.
"""
import datetime,json,subprocess,tempfile,pathlib,os,time,re
from concurrent.futures import ThreadPoolExecutor
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f
CORE=f.C.parent/"vr_workdir_cleanup_lock_core_test"
KEY="orchestrator.workdir_maintenance"
P="/api/v1/maintenance/workdir/cleanup"
STAMP="2026-01-01T00:00:00Z"
def seed(value):
    f.sql(f"DELETE FROM app_settings WHERE key='{KEY}'")
    if value is not None:
        raw=json.dumps(value,ensure_ascii=False).replace("'","''")
        f.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{KEY}','{raw}'::jsonb,9,'{STAMP}')")
def snapshot():
    r=f.sql(f"SELECT jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z')::text FROM app_settings WHERE key='{KEY}'")
    return json.loads(r) if r else None
def request(port,auth=True):
    req=Request(f"http://127.0.0.1:{port}{P}",method="POST",headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {})
    try:r=urlopen(req,timeout=10)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)
def core(db,mode,*args,gate="true",ttl="900"):
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP=gate,
             WORKDIR_MAINTENANCE_LOCK_TTL_SECONDS=ttl)
    return json.loads(subprocess.check_output([str(CORE),mode,*map(str,args)],env=env,text=True,timeout=8))
def iso(dt):
    return dt.isoformat(timespec="microseconds")
def predicate_oracle(tmp):
    # Exact original Chrono parser/DateTime comparison at frozen time, including
    # nanosecond/leap/offset/calendar edge cases. No database.
    p=pathlib.Path(tmp)/"chrono-oracle";p.mkdir();(p/"src").mkdir()
    (p/"Cargo.toml").write_text('[package]\nname="vr-lock-time-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nchrono="=0.4.45"\n')
    (p/"src/main.rs").write_text('''use chrono::{DateTime,Utc};
fn main(){let a:Vec<_>=std::env::args().collect();
let now=DateTime::<Utc>::from_timestamp(a[2].parse().unwrap(),a[3].parse().unwrap()).unwrap();
let active=DateTime::parse_from_rfc3339(&a[1]).ok().is_some_and(|v|v>now);
println!("{}",u8::from(active));}
''')
    env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
    subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
    rust=p/"target/debug/vr-lock-time-oracle"
    sec=int(datetime.datetime(2026,1,1,tzinfo=datetime.timezone.utc).timestamp())
    values=["2026-01-01T00:00:00Z","2026-01-01t00:00:00.000000001z","2026-01-01 00:00:00.000000001+00:00",
            "2026-01-01T08:00:00.000000002+08:00","2025-12-31T16:00:00.000000001−08:00",
            "2025-12-31T23:59:60.999999999Z","2026-01-01T00:00:00.123456789999999Z",
            "2026-01-01T00:00:00.Z","2026-01-01T00:00:00,1Z","2026-01-01T00:00:00+0000",
            "2026-02-30T00:00:00Z","2026-01-01T24:00:00Z","2026-01-01T00:00:00+24:00","2026-01-01T00:00:00Z ",
            "2026-01-01T00:00:00+23:59","2026-01-01T00:00:00-23:59","2026-01-01T00:00:00+00:60",
            "0000-01-01T00:00:00Z","9999-12-31T23:59:59Z","2026-01-01T00:00:00.01Z","invalid",""]
    for value in values:
        for nano in (0,1,123456789,999999999):
            args=[value,str(sec),str(nano)]
            a=subprocess.check_output([str(rust),*args],text=True).strip()
            b=subprocess.check_output([str(CORE),"predicate",*args],text=True).strip()
            assert a==b,(value,nano,a,b)
    print("PASS",len(values)*4,"actual Chrono frozen RFC3339/fraction/leap/offset expiry cases",flush=True)
def main():
    instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-workdir-lock-") as tmp:
            root=pathlib.Path(tmp);empty=root/"explicit-empty-root";empty.mkdir()
            original=f.env_for
            f.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_WORK_DIR=str(empty),
                VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP=gate,WORKDIR_MAINTENANCE_LOCK_TTL_SECONDS="900")
            now=datetime.datetime.now(datetime.timezone.utc);future=now+datetime.timedelta(hours=1);past=now-datetime.timedelta(hours=1)
            extra={"opaque":{"keep":1},"history":[1,2]}
            cases=[
              (None,200),({},200),(extra,200),(dict(extra,lock_owner="python:old",lock_until=iso(future)),409),
              (dict(extra,lock_owner="python:old",lock_until=iso(past)),200),
              (dict(extra,lock_owner="",lock_until=iso(future)),200),
              (dict(extra,lock_owner=123,lock_until=iso(future)),200),
              (dict(extra,lock_owner=" ",lock_until=iso(future)),409),
              (dict(extra,lock_owner="python:old",lock_until="invalid"),200),
              (dict(extra,lock_owner="python:old",lock_until="9999-12-31 23:59:59z"),409),
              (dict(extra,lock_owner="python:old",lock_until="9999-12-31t23:59:59−01:00"),409),
              (dict(extra,lock_owner="python:old",lock_until="9999-02-30T00:00:00Z"),200),
              (dict(extra,lock_owner="python:old",lock_until="9999-01-01T00:00:00+24:00"),200),
              (dict(extra,lock_owner="python:old",lock_until=None),200)]
            fast=os.environ.get("VIDEOROLL_WORKDIR_LOCK_FAST")=="1"
            for gate in (("true",) if fast else ("false","true")):
                rust=f.start(f.RUST,root,db);instances.append(rust)
                for i,(value,status) in enumerate([] if fast else cases if gate=="true" else cases[:4]):
                    if gate=="false":status=409
                    seed(value);before=snapshot()
                    assert not list(empty.iterdir()) # no deletion candidates, ever
                    a,report=request(rust[2]);arow=snapshot()
                    seed(value)
                    b=core(db,"roundtrip",gate=gate);brow=snapshot()
                    assert a==b["status"]==status,(gate,i,a,b)
                    assert arow==brow,(gate,i,arow,brow)
                    if status==200:
                        assert report["deleted_dirs"]==0 and report["deleted_paths"]==[] and not list(empty.iterdir())
                        assert arow["version"]==(1 if value is None else 9)
                        assert "lock_owner" not in arow["v"] and "lock_until" not in arow["v"]
                    else:assert arow==before
                    print("PASS",gate,i,status,flush=True)
                seed(extra);before=snapshot();assert request(rust[2],False)[0]==401 and before==snapshot()
                if gate=="true":
                    seed(extra)
                    # Actual Rust cannot acquire active C owner and cannot
                    # clear it. Two independent C callers contend for same row.
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        results=list(pool.map(lambda _:core(db,"acquire"),range(2)))
                    assert sorted(r["status"] for r in results)==[200,409],results
                    owner=next(r["owner"] for r in results if r["status"]==200)
                    assert re.fullmatch(r"rust:\d+:[0-9a-f-]{36}",owner)
                    state=snapshot();assert state["v"]["lock_owner"]==owner and state["version"]==9
                    assert request(rust[2])[0]==409 and snapshot()==state
                    time.sleep(.01)
                    r=core(db,"renew",owner,900);assert r["status"]==200 and r["held"]
                    after=snapshot();assert after["v"]["lock_owner"]==owner and after["version"]==9
                    assert datetime.datetime.fromisoformat(after["v"]["lock_until"])>datetime.datetime.fromisoformat(state["v"]["lock_until"])
                    wrong="rust:1:00000000-0000-4000-8000-000000000000"
                    assert core(db,"renew",wrong,900)["status"]==409 and snapshot()==after
                    invalid=core(db,"renew",owner,0);assert invalid["status"]==409 and not invalid["held"] and snapshot()==after
                    assert core(db,"release",wrong,900)["status"]==200 and snapshot()==after
                    # Expired owner cannot renew, and a stale release cannot
                    # clear the replacement after a new acquire.
                    f.sql(f"UPDATE app_settings SET value_json=jsonb_set(value_json,'{{lock_until}}','\"2000-01-01T00:00:00Z\"'::jsonb) WHERE key='{KEY}'")
                    expired=snapshot();assert core(db,"renew",owner,900)["status"]==409 and snapshot()==expired
                    new=core(db,"acquire");assert new["status"]==200 and new["owner"]!=owner
                    replacement=snapshot()
                    assert core(db,"release",owner,900)["status"]==200 and snapshot()==replacement
                    assert core(db,"release",new["owner"],900)["status"]==200
                    released=snapshot();assert released["v"]==extra and released["version"]==9
                    for envttl,expected in [("0",30),("-9",30),("3601",3600),(" 60",900),("+31",31),("9999999999999999999999999",900)]:
                        seed(extra);r=core(db,"acquire",ttl=envttl);assert r["status"]==200 and r["ttl"]==expected
                        until=datetime.datetime.fromisoformat(snapshot()["v"]["lock_until"])
                        left=(until-datetime.datetime.now(datetime.timezone.utc)).total_seconds()
                        assert expected-3<left<=expected+1,(envttl,left)
                        assert core(db,"release",r["owner"],expected)["status"]==200
                    # Missing-row claim is serialized by INSERT/row lock.
                    seed(None)
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        first=list(pool.map(lambda _:core(db,"acquire"),range(2)))
                    assert sorted(r["status"] for r in first)==[200,409],first
                    winner=next(r["owner"] for r in first if r["status"]==200)
                    assert snapshot()["version"]==1 and request(rust[2])[0]==409
                    assert core(db,"release",winner,900)["status"]==200 and snapshot()["v"]=={}
                    # Malformed/oversized rows never grant cleanup ownership.
                    seed({"lock_owner":"foreign","lock_until":"x"*65537});before=snapshot()
                    assert core(db,"acquire")["status"]==409 and snapshot()==before
                    seed(["not an object"]);before=snapshot()
                    assert core(db,"acquire")["status"]==500 and snapshot()==before
                    seed(extra);before=snapshot()
                    holder=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                        "BEGIN; SELECT value_json IS NOT NULL FROM app_settings WHERE key='orchestrator.workdir_maintenance' FOR UPDATE; SELECT pg_sleep(3); ROLLBACK;"],
                        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
                    try:
                        for _ in range(30):
                            if f.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%orchestrator.workdir_maintenance%')")=="t":break
                            time.sleep(.05)
                        else:raise AssertionError("fixture row lock missing")
                        start=time.monotonic();locked=core(db,"acquire");duration=time.monotonic()-start
                        assert locked["status"]==500 and duration<1.5 and snapshot()==before,(locked,duration)
                    finally:holder.wait(timeout=6)
                    print("PASS single-owner cross-process contention (first/existing rows), Rust rejects live C lease, owner-only renewal/expiry/release, TTL clamps, malformed/oversized/held row fail closed",flush=True)
                f.stop(rust);instances.clear()
            if not fast:predicate_oracle(root)
            # An empty isolated root completes while retaining unrelated lock settings.
            seed(extra)
            c=f.start(f.C,root,db);instances.append(c)
            status,body=request(c[2])
            state=snapshot()
            assert status==200 and body["deleted_dirs"]==0 and state["v"]==extra and state["version"]==9
            assert not list(empty.iterdir())
            print("PASS C HTTP empty root, shared lease release and preserved settings")
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
