#!/usr/bin/env python3
"""Typed soft-disable vs original standalone router on synthetic PG only."""
import argparse,json,os,pathlib,subprocess,tempfile,time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import sau_direct_intake_fixture as d
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
SECRET="FAKE-PRIVATE-SYNTHETIC-SECRET"
OK=(200,{"ok":True})
MISSING=(404,{"detail":"resource not found: social account not found"})
LOGIN=(409,{"detail":"conflict: account is busy; wait for browser login"})
BUSY=(409,{"detail":"conflict: account is busy; wait for the current check or publish job"})
FAIL=(500,{"detail":"internal server error"})
def request(port,id,auth=d.TOKEN):
    headers={"x-videoroll-internal-token":auth} if auth else {}
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/accounts/{id}",method="DELETE",headers=headers),timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)
def account(platform="douyin",check="valid",active=True):
    id=str(uuid4());name="合成账户_"+id
    f.sql(f"""INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state,rotated_at,last_checked_at,last_check_message,created_at)
      VALUES('{id}','{platform}',{f.literal(name)},{f.literal(SECRET)},{'true' if active else 'false'},'{check}',
      '2026-01-01 10:20:30.123+00','2026-01-02 10:20:30.123456+00','synthetic prior check','2026-01-01 03:04:05+00')""")
    return id,name
def job(id,platform,state):
    tid,jid=str(uuid4()),str(uuid4())
    f.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status) VALUES('{tid}','youtube','https://example.invalid/{tid}','authorized','created');
      INSERT INTO publish_jobs(id,task_id,account_id,platform,state,meta_json,response_json) VALUES('{jid}','{tid}','{id}','{platform}','{state}','{{"fixture":true}}','{{"test":true}}');""")
    return jid
def login(platform,name,status="pending",engine="rust-sau-login"):
    id=str(uuid4())
    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json)
      VALUES('{id}','fixture-disable:{id}','{engine}','{status}',{js({"platform":platform,"account_name":name,"private":SECRET})},'{{"state":"running"}}')""")
    return id
def rows(table,where):
    return json.loads(f.sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(t) ORDER BY id),'[]')::text FROM {table} t WHERE {where}"))
def snapshot(id):
    return {"account":rows("accounts",f"id='{id}'"),"jobs":rows("publish_jobs",f"account_id='{id}'"),
            "tasks":rows("tasks",f"id IN (SELECT task_id FROM publish_jobs WHERE account_id='{id}')"),
            "inbox":rows("operation_inbox","true")}
def expected(before,out):
    if out==OK:
        assert len(before["account"])==1
        before["account"][0].update(is_active=False,secrets_encrypted="",check_state="unchecked",last_check_message=None)
    return before
def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    d.RUST=pathlib.Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"]).resolve()
    d.DRIVER=pathlib.Path(os.environ["VIDEOROLL_SAU_ACCOUNT_DISABLE_FIXTURE"]).resolve()
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            rust=d.launch(root,db,marker);port=rust[2]
            def driver(id):return d.driver(root,db,marker,id)
            fake_id,_=account()
            foreign=rows("accounts",f"id='{fake_id}'")
            for kind in ("rust","c"):
                call=(lambda id:request(port,id)) if kind=="rust" else driver
                missing=str(uuid4());assert call(missing)==MISSING
                for platform,check,active,publish,login_kind,out in (
                    ("bilibili","valid",True,None,None,MISSING),
                    ("douyin","valid",True,"queued",None,OK),
                    ("xiaohongshu","valid",True,"unknown",None,OK),
                    ("kuaishou","valid",False,"published",None,OK),
                    ("douyin","checking",True,None,None,BUSY),
                    ("xiaohongshu","valid",True,"submitting",None,BUSY),
                    ("kuaishou","checking",True,"submitting","pending",LOGIN),
                    ("douyin","valid",True,None,"processing",LOGIN),
                    ("xiaohongshu","valid",True,None,"wrong_name",OK),
                    ("kuaishou","valid",True,None,"wrong_platform",OK),
                    ("douyin","valid",True,None,"wrong_engine",OK),
                    ("xiaohongshu","valid",True,None,"completed",OK),
                    ("kuaishou","valid",True,None,"failed",OK),
                    ("douyin","valid",True,"submitted","ignored_invalid",OK)):
                    id,name=account(platform,check,active)
                    if publish:job(id,platform,publish)
                    lid=None
                    if login_kind:
                        lp="douyin" if login_kind=="wrong_platform" else platform
                        ln=name+"x" if login_kind=="wrong_name" else name
                        engine="rust-sau-check" if login_kind=="wrong_engine" else "rust-sau-login"
                        status=login_kind if login_kind in ("pending","processing","completed","failed") else "pending"
                        lid=login(lp,ln,status,engine)
                        if login_kind=="ignored_invalid":
                            # Static DTO must not decode unrelated JSON numeric or account timestamps.
                            f.sql(f"""UPDATE operation_inbox SET request_json=jsonb_build_object('platform','xiaohongshu','account_name',{f.literal(name)},'ignored','1e309'::jsonb) WHERE id='{lid}';
                            UPDATE accounts SET created_at='infinity',rotated_at='-infinity',last_checked_at='294000-01-01' WHERE id='{id}'""")
                    before=snapshot(id);res=call(id)
                    assert res==out,(kind,platform,check,publish,login_kind,res,out)
                    assert snapshot(id)==expected(before,out),(kind,login_kind,res)
                    assert SECRET not in str(res)
                    if lid:f.sql(f"DELETE FROM operation_inbox WHERE id='{lid}'")
                    assert rows("accounts",f"id='{fake_id}'")==foreign
            assert request(port,fake_id,None)[0]==401 and request(port,fake_id,"wrong")[0]==403
            assert rows("accounts",f"id='{fake_id}'")==foreign
            print("PASS Rust/C account disable cases: full retained jobs/tasks/login, three platforms, busy priority, no secret DTO, inactive/idempotent and ignored malformed decode",flush=True)
            id,_=account();job(id,"douyin","unknown");before=snapshot(id)
            with ThreadPoolExecutor(max_workers=6) as pool:
                results=list(pool.map(lambda i:request(port,id) if i%2 else driver(id),range(6)))
            assert results==[OK]*6 and snapshot(id)==expected(before,OK)
            # Both callers must wait on the account lock and see a new
            # submitting row after its transaction commits.
            for call in (lambda id:request(port,id),driver):
                id,_=account();jid=job(id,"douyin","queued")
                lock=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
                try:
                    lock.stdin.write(f"BEGIN; SELECT id FROM accounts WHERE id='{id}' FOR UPDATE; UPDATE publish_jobs SET state='submitting' WHERE id='{jid}'; SELECT 'LOCKED';\n")
                    lock.stdin.flush()
                    assert lock.stdout.readline().strip()==id
                    assert lock.stdout.readline().strip()=="LOCKED"
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        fut=pool.submit(call,id);time.sleep(.35);assert not fut.done()
                        lock.stdin.write("COMMIT;\n\\q\n");lock.stdin.flush();assert lock.wait(timeout=3)==0
                        assert fut.result(timeout=8)==BUSY
                    assert rows("accounts",f"id='{id}'")[0]["secrets_encrypted"]==SECRET
                    assert rows("publish_jobs",f"id='{jid}'")[0]["state"]=="submitting"
                finally:
                    if lock.poll() is None:lock.kill();lock.wait()
            print("PASS six concurrent typed/HTTP calls and account-lock competing publication",flush=True)
            f.sql("CREATE FUNCTION fixture_disable_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture disable rollback'; END;$$")
            for deferred in (False,True):
                timing="CONSTRAINT TRIGGER fixture_disable_fail AFTER UPDATE" if deferred else "TRIGGER fixture_disable_fail BEFORE UPDATE"
                clause=" DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON accounts{clause} FOR EACH ROW EXECUTE FUNCTION fixture_disable_fail()")
                try:
                    for call in (lambda id:request(port,id),driver):
                        id,_=account();job(id,"douyin","queued");before=snapshot(id)
                        assert call(id)==FAIL and snapshot(id)==before
                finally:f.sql("DROP TRIGGER fixture_disable_fail ON accounts")
            f.sql("DROP FUNCTION fixture_disable_fail()")
            env={"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
            for override in ({"PGHOSTADDR":"127.0.0.1"},{"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db+"&port=5432"},{"VR_SAU_INTAKE_FIXTURE_MARKER":"0"*32}):
                proc=subprocess.run([str(d.DRIVER),fake_id],env=dict(env,**override),capture_output=True,timeout=5)
                assert proc.returncode==2
            assert rows("accounts",f"id='{fake_id}'")==foreign
            print("PASS immediate/deferred rollback and guarded private driver",flush=True)
        finally:
            if rust:d.stop(rust);d.trace(rust[3],root,d.RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
