#!/usr/bin/env python3
"""Actual Rust HTTP vs standalone isolated C DB transaction driver (no C HTTP route)."""
import base64
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import hmac
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import source_recovery_differential as f

SECRET = "desktop-grant-test-only-secret"
PW = "isolated-synthetic-password-hash"
MARKER = secrets.token_hex(16)
DRIVER = f.ROOT / "backend/c/.deps/cmake-debug/vr_desktop_grants_transaction_driver"
RESOURCE = str(uuid4())
OTHER_RESOURCE = str(uuid4())
def digest(value):
    return hashlib.sha256(value.encode()).hexdigest()
def mint(token, expiry=None):
    expiry = int(time.time())+1000 if expiry is None else expiry
    secret = "v1."+hmac.new(SECRET.encode(),b"videoroll-admin-cookie:v1",hashlib.sha256).hexdigest()
    key = hashlib.sha256(f"videoroll-admin-cookie-key:v1:{secret}:{PW}".encode()).digest()
    message = f"{token}.{expiry}"
    return message+"."+base64.urlsafe_b64encode(hmac.new(key,message.encode(),hashlib.sha256).digest()).decode().rstrip("=")
DEVICE, OTHER, EXPIRED = mint("fixture-device"), mint("fixture-other"), mint("fixture-old",1)
def cookie(value):
    return ["videoroll_admin_device="+value] if value else []
def row(token,dates=False):
    fields="subject,scope_json,status,last_error,consumed_at IS NOT NULL AS consumed,revoked_at IS NOT NULL AS revoked"
    if dates: fields+=",expires_at,created_at,updated_at,consumed_at"
    return json.loads(f.sql(f"SELECT row_to_json(q) FROM (SELECT {fields} FROM desktop_access_grants WHERE token_hash={f.literal(digest(token))}) q"))
def check_unchanged(token, call):
    before=row(token,True);result=call();assert row(token,True)==before
    return result
def main():
    original=f.env_for
    f.env_for=lambda root,db:dict(original(root,db),INTERNAL_API_SECRET=SECRET)
    try:
        db=f.initialize()
        f.sql("CREATE TABLE desktop_grant_test_guard(marker text primary key); INSERT INTO desktop_grant_test_guard VALUES("+f.literal(MARKER)+");"
              "INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth',jsonb_build_object('password_hash',"+f.literal(PW)+"::text),1) ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        with tempfile.TemporaryDirectory(prefix="vr-desktop-transaction-test-") as tmp:
            instance=f.start(f.RUST,Path(tmp),db)
            try:
                def rust(data,root=True):
                    headers={"x-videoroll-v2-internal-token":f.TOKEN}
                    if data.get("cookies"):headers["Cookie"]="; ".join(data["cookies"])
                    for name, key in (("x-original-uri","uri"),("x-desktop-grant","grant"),("x-desktop-resource","resource")):
                        if key in data:headers[name]=data[key]
                    create=data["op"]=="create"
                    req=Request(f"http://127.0.0.1:{instance[2]}"+("/api/v1/desktop/grants" if create else "/desktop/authorize" if root else "/api/v1/desktop/authorize"),
                                data=data["body"].encode() if create else None,headers=headers,method="POST" if create else "GET")
                    try:r=urlopen(req,timeout=10)
                    except HTTPError as e:r=e
                    with r:
                        if r.status==200:return {"status":200,**json.load(r)}
                        return {"status":r.status}
                def c(data):
                    result=subprocess.run([str(DRIVER)],input=json.dumps(data)+"\n",text=True,capture_output=True,timeout=12,
                        env={"VR_DESKTOP_FIXTURE_DATABASE_URL":db,"VR_DESKTOP_FIXTURE_MARKER":MARKER})
                    assert result.returncode==0,("driver exit",result.returncode)
                    return json.loads(result.stdout)
                def payload(body,who=DEVICE):
                    return {"op":"create","body":body,"cookies":cookie(who)}
                def pair(data,code):
                    for call in (rust,c): assert call(data)=={"status":code},("case",data["op"],code)
                body=json.dumps({"desktop_type":" LOGIN ","resource_id":RESOURCE.upper()})
                count=int(f.sql("SELECT count(*) FROM desktop_access_grants"))
                for who in (None,EXPIRED,"wrong.invalid.cookie"):
                    pair(payload(body,who),401);pair(payload("!",who),401)
                pair(payload("!"),400);pair(payload(" "*4097),413)
                for value in ({"desktop_type":"bad","resource_id":RESOURCE},{"desktop_type":"login","resource_id":"bad"},{"desktop_type":"login","resource_id":""}):
                    pair(payload(json.dumps(value)),400)
                pair({"op":"create","body":body,"cookies":["videoroll_admin_device=",*cookie(DEVICE)]},401)
                assert int(f.sql("SELECT count(*) FROM desktop_access_grants"))==count
                grants=[call(payload(body)) for call in (rust,c)]
                for grant in grants:
                    assert grant["status"]==200 and grant["desktop_type"]=="login" and grant["resource_id"]==RESOURCE and grant["reconnect_limit"]==8
                    assert len(base64.urlsafe_b64decode(grant["token"]+"="))==32 and len(grant["token"])==43
                    saved=row(grant["token"],True)
                    assert saved["subject"]==digest("videoroll-desktop-session:v1:"+DEVICE)
                    assert saved["scope_json"]=={"desktop_type":"login","resource_id":RESOURCE,"session_fingerprint":saved["subject"],"reconnect_limit":8,"reconnect_count":0}
                    assert saved["status"]=="active" and not saved["consumed"] and saved["last_error"] is None
                    assert grant["token"] not in json.dumps(saved)
                    expiry=datetime.fromisoformat(grant["expires_at"])
                    assert 285<(expiry-datetime.now(timezone.utc)).total_seconds()<305
                    assert abs((expiry-datetime.fromisoformat(saved["expires_at"])).total_seconds())<0.000002
                def scoped(token,path="/social-login/vnc.html",who=DEVICE,resource=RESOURCE):
                    return {"op":"authorize","cookies":cookie(who),"uri":f"{path}?grant={token}&resource={resource}"}
                for grant in grants:
                    token=grant["token"]
                    for data,code in [(scoped(token,who=None),401),(scoped(token,who=OTHER),403),
                        (scoped(token,resource=OTHER_RESOURCE),403),(scoped(token,path="/social-publish/vnc.html"),403),
                        (scoped(token,path="/social-login/../admin"),403),(scoped(token,path="/social-login/%2e%2e/admin"),403),
                        (scoped(token,path="/admin"),403),(scoped("missing"),403)]:
                        check_unchanged(token,lambda:pair(data,code))
                    for call in (rust,c,lambda d:rust(d,False)):
                        for _ in range(3):assert check_unchanged(token,lambda:call(scoped(token)))=={"status":204}
                    f.sql("UPDATE desktop_access_grants SET scope_json=scope_json||'{}'::jsonb||jsonb_build_object('extension',jsonb_build_object('preserve',true)),last_error='historical' WHERE token_hash="+f.literal(digest(token)))
                    data=scoped(token,"/social-login/websockify")
                    with ThreadPoolExecutor(16) as pool:
                        results=list(pool.map(lambda i:(rust if i%2 else c)(data)["status"],range(16)))
                    assert results.count(204)==8 and results.count(403)==8
                    saved=row(token)
                    assert saved["scope_json"]["reconnect_count"]==8 and saved["status"]=="consumed" and saved["consumed"]
                    assert saved["scope_json"]["extension"]=={"preserve":True} and saved["last_error"]=="historical" and not saved["revoked"]
                    check_unchanged(token,lambda:pair(scoped(token),403))
                for mode,error in (("expired","expired"),("revoked","invalid_scope"),("consumed","reconnect_limit_reached")):
                    for call in (rust,c):
                        grant=call(payload(body));token=grant["token"]
                        predicate=" WHERE token_hash="+f.literal(digest(token))
                        if mode=="expired":
                            f.sql("UPDATE desktop_access_grants SET expires_at=clock_timestamp()-interval '1 second'"+predicate)
                            check_unchanged(token,lambda:pair(scoped(token,who=OTHER),403))
                        elif mode=="revoked":
                            f.sql("UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_limit}','0')"+predicate)
                            check_unchanged(token,lambda:pair(scoped(token),204))
                        else:
                            f.sql("UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_count}','8')"+predicate)
                        assert call(scoped(token,"/social-login/websockify"))=={"status":403}
                        saved=row(token);assert (saved["status"],saved["last_error"])==(mode,error)
                        assert not saved["consumed"]
                # Lock holder starts before expiration, releases after. Check
                # using clock_timestamp after lock, never transaction now().
                for call in (rust,c):
                    grant=call(payload(body));token=grant["token"]
                    predicate=" WHERE token_hash="+f.literal(digest(token))
                    f.sql("UPDATE desktop_access_grants SET expires_at=clock_timestamp()+interval '2.5 seconds'"+predicate)
                    locker=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                        "-c","BEGIN; SELECT 1 FROM desktop_access_grants"+predicate+" FOR UPDATE; SELECT pg_sleep(3.5); COMMIT;"],stdout=subprocess.PIPE,text=True)
                    try:
                        # Independently observe lock: NOWAIT rejects while held.
                        for _ in range(50):
                            attempt=subprocess.run(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                                "SELECT 1 FROM desktop_access_grants"+predicate+" FOR UPDATE NOWAIT"],capture_output=True)
                            if attempt.returncode:break
                            time.sleep(.02)
                        else:raise AssertionError("lock not acquired")
                        assert f.sql("SELECT expires_at>clock_timestamp() FROM desktop_access_grants"+predicate)=="t"
                        assert call(scoped(token,"/social-login/websockify"))=={"status":403}
                    finally: locker.communicate(timeout=5)
                    assert row(token)["status"]=="expired" and not row(token)["consumed"]
                # A disposable trigger replaces the generated hash with an existing
                # fixture hash for exactly N attempts. PostgreSQL ON CONFLICT
                # still commits the trigger counter, proving retry budget.
                collision=rust(payload(body))["token"]
                collision_hash=digest(collision)
                f.sql("CREATE TABLE desktop_grant_collision_fixture(attempts int,budget int);"
                      "INSERT INTO desktop_grant_collision_fixture VALUES(0,0);"
                      "CREATE FUNCTION desktop_grant_collision_trigger() RETURNS trigger LANGUAGE plpgsql AS $$ "
                      "DECLARE n int; b int; BEGIN UPDATE desktop_grant_collision_fixture SET attempts=attempts+1 "
                      "RETURNING attempts,budget INTO n,b; IF n<=b THEN NEW.token_hash="+f.literal(collision_hash)+"; END IF; RETURN NEW; END $$;"
                      "CREATE TRIGGER desktop_grant_collision BEFORE INSERT ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION desktop_grant_collision_trigger()")
                for call in (rust,c):
                    for budget,expected in ((3,502),(2,200)):
                        f.sql(f"UPDATE desktop_grant_collision_fixture SET attempts=0,budget={budget}")
                        count=int(f.sql("SELECT count(*) FROM desktop_access_grants"))
                        result=check_unchanged(collision,lambda:call(payload(body)))
                        assert result["status"]==expected and f.sql("SELECT attempts FROM desktop_grant_collision_fixture")=="3"
                        assert int(f.sql("SELECT count(*) FROM desktop_access_grants"))==count+(expected==200)
                f.sql("DROP TRIGGER desktop_grant_collision ON desktop_access_grants; DROP FUNCTION desktop_grant_collision_trigger(); DROP TABLE desktop_grant_collision_fixture")
                # Immediate insert and update errors, plus deferred COMMIT
                # failures must not leave a token or reconnect state behind.
                f.sql("CREATE FUNCTION desktop_grant_fixture_error() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic failure'; END $$;"
                      "CREATE TRIGGER desktop_grant_insert_error BEFORE INSERT ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION desktop_grant_fixture_error()")
                count=int(f.sql("SELECT count(*) FROM desktop_access_grants"))
                pair(payload(body),500)
                assert int(f.sql("SELECT count(*) FROM desktop_access_grants"))==count
                f.sql("DROP TRIGGER desktop_grant_insert_error ON desktop_access_grants")
                f.sql("CREATE CONSTRAINT TRIGGER desktop_grant_insert_error AFTER INSERT ON desktop_access_grants DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION desktop_grant_fixture_error()")
                pair(payload(body),500)
                assert int(f.sql("SELECT count(*) FROM desktop_access_grants"))==count
                f.sql("DROP TRIGGER desktop_grant_insert_error ON desktop_access_grants")
                grant=rust(payload(body));token=grant["token"]
                for kind in ("BEFORE","DEFERRED"):
                    if kind=="BEFORE":
                        f.sql("CREATE TRIGGER desktop_grant_update_error BEFORE UPDATE ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION desktop_grant_fixture_error()")
                    else:
                        f.sql("CREATE CONSTRAINT TRIGGER desktop_grant_update_error AFTER UPDATE ON desktop_access_grants DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION desktop_grant_fixture_error()")
                    check_unchanged(token,lambda:pair(scoped(token,"/social-login/websockify"),500))
                    f.sql("DROP TRIGGER desktop_grant_update_error ON desktop_access_grants")
                f.sql("DROP FUNCTION desktop_grant_fixture_error()")
                assert c(scoped(token,"/social-login/websockify"))=={"status":204}
                assert row(token)["scope_json"]["reconnect_count"]==1
                # SQL projection bounds oversized persisted JSON before transfer.
                # Rust accepts an irrelevant oversized extension; C refuses it
                # safely without update, but expiry precedes scope parse.
                token=rust(payload(body))["token"]
                predicate=" WHERE token_hash="+f.literal(digest(token))
                f.sql("UPDATE desktop_access_grants SET scope_json=scope_json||jsonb_build_object('large',repeat('x',70000))"+predicate)
                assert f.sql("SELECT (CASE WHEN octet_length(scope_json::text)<=65536 THEN scope_json::text ELSE NULL END) IS NULL FROM desktop_access_grants"+predicate)=="t"
                assert check_unchanged(token,lambda:rust(scoped(token)))=={"status":204}
                assert check_unchanged(token,lambda:c(scoped(token)))=={"status":403}
                assert check_unchanged(token,lambda:c(scoped(token,"/social-login/websockify")))=={"status":403}
                f.sql("UPDATE desktop_access_grants SET expires_at=clock_timestamp()-interval '1 second'"+predicate)
                assert check_unchanged(token,lambda:c(scoped(token,who=OTHER)))=={"status":403}
                assert c(scoped(token))=={"status":403}
                assert row(token)["status"]=="expired"
                print("PASS: injected 3 hash collisions=>502 and 2 collisions=>success, exact immediate/deferred insert/update failure rollback, SQL-side oversized scope fail-closed")
                print("PASS: isolated Rust / C transaction grant create, cookie-only, no plaintext token, TTL, owner/resource/type, static no spend, mixed 16-way reconnect fence (8/8), invalid/exhausted/expired transitions, lock-wait expiry")
            finally:f.stop(instance)
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
