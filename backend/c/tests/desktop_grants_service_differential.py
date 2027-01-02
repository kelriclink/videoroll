#!/usr/bin/env python3
"""B93 draft: genuine original HTTP versus dormant C service adapter.
No C HTTP registration; only marker-guarded Unix PG and synthetic cookies.
Historical fixture body retained for source review only. The old supervisor is
not qualified; do not remove this unconditional stop without porting ownership,
process identity and cleanup fences to the independently reviewed modern fixture.
"""
raise SystemExit("B93 fixture disabled: modern owned PG/process supervisor required")

import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from datetime import datetime, timezone, timedelta
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import subprocess
import tempfile
import threading
import time
from uuid import uuid4

import canonical_import_presets_wire as wire
import subtitle_retranslate_completion_differential as base
import re

def namespace():
    parent = os.environ["VIDEOROLL_B67_PARENT_NETNS"]
    assert re.fullmatch(r"net:\[[0-9]{1,20}\]", parent)
    assert os.readlink("/proc/self/ns/net") not in (parent, os.readlink("/proc/1/ns/net"))
    links = json.loads(subprocess.check_output(["ip", "-j", "link", "show"], text=True))
    assert len(links) == 1 and links[0]["ifname"] == "lo" and "UP" in links[0]["flags"]
    for af in ("-4", "-6"):
        assert json.loads(subprocess.check_output(["ip", af, "-j", "route", "show"], text=True)) == []
    assert not any(k.startswith(("PG", "DOCKER_")) or "proxy" in k.lower() for k in os.environ)


def digest(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def binary_check(p, key):
    assert p.is_absolute() and p.is_file()
    expected = os.environ[key]
    assert re.fullmatch(r"[0-9a-f]{64}", expected) and digest(p) == expected

SECRET="desktop-grant-test-only-secret"
PASSWORD="isolated-synthetic-password-hash"
RESOURCE=str(uuid4())
OTHER_RESOURCE=str(uuid4())
def sha(s):return hashlib.sha256(s.encode()).hexdigest()
def mint(label,expires=None,display=None):
    expires=int(time.time())+1800 if expires is None else expires
    secret="v1."+hmac.new(SECRET.encode(),b"videoroll-admin-cookie:v1",hashlib.sha256).hexdigest()
    key=hashlib.sha256(f"videoroll-admin-cookie-key:v1:{secret}:{PASSWORD}".encode()).digest()
    mac=hmac.new(key,f"{label}.{expires}".encode(),hashlib.sha256).digest()
    return f"{label}.{expires if display is None else display}."+base64.urlsafe_b64encode(mac).decode().rstrip("=")
def cookies(value):return ["videoroll_admin_device="+value] if value else []
def payload(body,who):
    return {"op":"create","body":body,"cookies":cookies(who),"gate":True,"raw":True,"cookies_validated":True,"proxy":True}
def scoped(token,who,path="/social-login/websockify",resource=RESOURCE):
    return {"op":"authorize","cookies":cookies(who),"uri":[path],"grant":[token],"resource":[resource],
            "gate":True,"raw":True,"cookies_validated":True,"proxy":True}
@contextmanager
def own_root():
    root=Path(tempfile.mkdtemp(prefix="vr-b93-",dir="/tmp"));identity=root.lstat();clean={"safe":False}
    try:yield root,clean
    finally:
        current=root.lstat()
        if clean["safe"] and (current.st_dev,current.st_ino)==(identity.st_dev,identity.st_ino):
            shutil.rmtree(root);assert not root.exists()
        else:print("HOLD private B93 evidence retained",root,flush=True)

def main():
    assert __debug__
    namespace()
    rust=Path(os.environ["VIDEOROLL_B93_RUST"]);driver=Path(os.environ["VIDEOROLL_B93_DRIVER"])
    binary_check(rust,"VIDEOROLL_B93_RUST_SHA256");binary_check(driver,"VIDEOROLL_B93_DRIVER_SHA256")
    with own_root() as (root,clean):
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C",
             "INTERNAL_API_SECRET":SECRET}
        pg=base.OwnedPG(root,env);instance=None;launch_uncertain=False
        driver_uncertain=threading.Event()
        try:
            db=pg.start();pg.verify();marker=secrets.token_hex(16);api_token=secrets.token_hex(32)
            base.write(pg,f"CREATE TABLE desktop_b93_test_guard(marker text primary key); INSERT INTO desktop_b93_test_guard VALUES('{marker}');")
            base.write(pg,"INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth',"
                       "jsonb_build_object('password_hash','"+PASSWORD+"'),1) ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
            work=root/"rust";work.mkdir();launch_uncertain=True
            instance=wire.launch(rust,work,db,api_token,env);launch_uncertain=False
            pg.assert_snapshot_equivalence()
            def original(data,alias=False):
                create=data["op"]=="create"
                path="/api/v1/desktop/grants" if create else ("/api/v1/desktop/authorize" if alias else "/desktop/authorize")
                body=data["body"].encode() if create else None
                conn=http.client.HTTPConnection("127.0.0.1",instance[2],timeout=15)
                try:
                    conn.putrequest("POST" if create else "GET",path)
                    conn.putheader("x-videoroll-v2-internal-token",api_token)
                    for h in data.get("cookies",[]):conn.putheader("Cookie",h)
                    for name,key in (("x-original-uri","uri"),("x-desktop-grant","grant"),("x-desktop-resource","resource")):
                        for h in data.get(key,[]):conn.putheader(name,h)
                    if create:
                        conn.putheader("Content-Type","application/json");conn.putheader("Content-Length",str(len(body)))
                    conn.endheaders(body)
                    r=conn.getresponse();raw=r.read(65537);assert len(raw)<=65536
                    return {"status":r.status,**(json.loads(raw) if raw else {})}
                finally:conn.close()
            def candidate(data):
                trace=root/("driver-trace-"+secrets.token_hex(12));argv=[str(driver)]
                c_env={"PATH":env["PATH"],"HOME":str(root),"LC_ALL":"C",
                       "VR_DESKTOP_B93_FIXTURE_DATABASE_URL":db,"VR_DESKTOP_B93_FIXTURE_MARKER":marker}
                proc=subprocess.Popen(["strace","-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                                       "-o",str(trace),*argv],stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE,text=True,env=c_env,start_new_session=True)
                try:
                    out,err=proc.communicate(json.dumps(data)+"\n",timeout=20)
                except BaseException:
                    driver_uncertain.set()
                    if proc.poll() is None:
                        assert os.getpgid(proc.pid)==proc.pid and os.getsid(proc.pid)==proc.pid
                        os.killpg(proc.pid,signal.SIGTERM)
                        try:proc.communicate(timeout=5)
                        except subprocess.TimeoutExpired:
                            assert proc.poll() is None and os.getpgid(proc.pid)==proc.pid and os.getsid(proc.pid)==proc.pid
                            os.killpg(proc.pid,signal.SIGKILL);proc.communicate(timeout=5)
                    raise
                try:
                    try:os.killpg(proc.pid,0)
                    except ProcessLookupError:pass
                    else:raise AssertionError("owned driver group remains")
                    wire.trace_check((None,None,None,trace,argv),pg.socket)
                    assert proc.returncode==0 and not err,("driver status",proc.returncode)
                    return json.loads(out)
                except BaseException:
                    driver_uncertain.set();raise
            def row(token):
                value=pg.sql("SELECT to_jsonb(g)::text FROM desktop_access_grants g WHERE token_hash='"+sha(token)+"'")
                assert value
                return json.loads(value)
            def unchanged(data,status,detail=None,compare=True):
                before=pg.snapshot()
                c=candidate(data)
                assert c["status"]==status,(data["op"],status,c.get("status"))
                if detail:assert c.get("detail")==detail
                if compare:
                    a=original(data);assert a==c,(data["op"],a.get("status"),c.get("status"))
                assert pg.snapshot()==before
            who=mint("synthetic-device");other=mint("synthetic-other")
            old=mint("synthetic-expired",1)
            body=json.dumps({"desktop_type":" LOGIN ","resource_id":RESOURCE.upper()})
            # Gate is not controllable by real HTTP. The fixture toggles it to
            # demonstrate fail closed before any business read/write.
            for field in ("gate","raw","cookies_validated"):
                unchanged(dict(payload(body,who),**{field:False}),401,"not authorized",False)
            for value in (None,old,"wrong.invalid.cookie"):
                unchanged(payload(body,value),401,"not authorized");unchanged(payload("!",value),401)
            unchanged(payload("!",who),400,"invalid input: invalid desktop grant payload")
            unchanged(payload(" "*4097,who),413,"payload too large: desktop grant payload too large")
            for value,detail in (({"desktop_type":"bad","resource_id":RESOURCE},"unsupported desktop type"),
                                 ({"desktop_type":"login","resource_id":"bad"},"desktop resource_id must be a UUID"),
                                 ({"desktop_type":"login","resource_id":""},"desktop resource_id length invalid")):
                unchanged(payload(json.dumps(value),who),400,"invalid input: "+detail)
            unchanged(dict(payload(body,who),cookies=["videoroll_admin_device=",*cookies(who)]),401)
            # Leading +/-zero spelling versus canonical signature, with owner
            # fingerprint still based on exact original trimmed cookie.
            exp=int(time.time())+1800;plus=mint("synthetic-plus",exp,"+000"+str(exp))
            def issued(data,call,owner):
                before=datetime.now(timezone.utc)
                result=call(data)
                after=datetime.now(timezone.utc)
                assert result["status"]==200 and result["desktop_type"]=="login" and result["resource_id"]==RESOURCE
                assert result["reconnect_limit"]==8 and len(result["token"])==43
                raw=base64.urlsafe_b64decode(result["token"]+"=")
                assert len(raw)==32 and all(raw[i+6]>>4==4 and raw[i+8]>>6==2 for i in (0,16))
                saved=row(result["token"])
                assert saved["token_hash"]==sha(result["token"]) and result["token"] not in json.dumps(saved)
                assert saved["subject"]==sha("videoroll-desktop-session:v1:"+owner)
                assert saved["scope_json"]=={"desktop_type":"login","resource_id":RESOURCE,
                    "session_fingerprint":saved["subject"],"reconnect_limit":8,"reconnect_count":0}
                assert saved["status"]=="active" and saved["consumed_at"] is None and saved["last_error"] is None
                receipt=datetime.fromisoformat(result["expires_at"].replace("Z","+00:00"))
                stored=datetime.fromisoformat(saved["expires_at"])
                assert before+timedelta(seconds=299)<=receipt<=after+timedelta(seconds=301)
                assert abs((receipt-stored).total_seconds())<=.000001
                return result["token"]
            tokens=[issued(payload(body,who),call,who) for call in (original,candidate)]
            plus_tokens=[issued(payload(body,plus),call,plus) for call in (original,candidate)]
            for token in plus_tokens:
                unchanged(scoped(token,who,"/social-login/index.html"),403)
                unchanged(scoped(token,plus,"/social-login/index.html"),204)
            for token in tokens:
                unchanged(dict(scoped(token,who),proxy=False),401,"not authorized",False)
                unchanged(scoped(token,other),403)
                unchanged(scoped(token,who,resource=OTHER_RESOURCE),403)
                unchanged(scoped(token,who,"/social-publish/index.html"),403)
                unchanged(scoped(token,who,"/social-login/../other"),403)
                unchanged(scoped(token,who,"/social-login/index.html"),204)
                before=row(token)
                assert original(scoped(token,who,"/social-login/index.html"),alias=True)=={"status":204}
                assert row(token)==before
                # Ambiguous proxy headers are deliberately fail-closed C-only.
                unchanged(dict(scoped(token,who),grant=[token,"synthetic-extra"]),403,compare=False)
                # Mixed Rust/C concurrent consumers share the same row lock.
                with ThreadPoolExecutor(max_workers=16) as pool:
                    replies=list(pool.map(lambda i:(original if i%2 else candidate)(scoped(token,who)),range(16)))
                assert sum(x["status"]==204 for x in replies)==8 and sum(x["status"]==403 for x in replies)==8
                final=row(token);assert final["status"]=="consumed" and final["scope_json"]["reconnect_count"]==8
                assert final["consumed_at"] is not None
                unchanged(scoped(token,who),403)
            # Expired/invalid/exhausted branch transitions, exact unchanged
            # wrong-owner precedence before expiry, no static consumption.
            for call in (original,candidate):
                for mode,error in (("expired","expired"),("revoked","invalid_scope"),("consumed","reconnect_limit_reached")):
                    token=issued(payload(body,who),call,who);predicate=" WHERE token_hash='"+sha(token)+"'"
                    if mode=="expired":
                        base.write(pg,"UPDATE desktop_access_grants SET expires_at=clock_timestamp()-interval '1 second'"+predicate)
                        unchanged(scoped(token,other),403)
                    elif mode=="revoked":
                        base.write(pg,"UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_limit}','0')"+predicate)
                        unchanged(scoped(token,who,"/social-login/index.html"),204)
                    else:base.write(pg,"UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_count}','8')"+predicate)
                    assert call(scoped(token,who))["status"]==403
                    saved=row(token);assert (saved["status"],saved["last_error"])==(mode,error) and saved["consumed_at"] is None
            # A row lock acquired before expiry releases after it; the
            # original/C owner checks must evaluate expiry AFTER the wait.
            for call in (original,candidate):
                token=issued(payload(body,who),call,who)
                predicate=" WHERE token_hash='"+sha(token)+"'"
                base.write(pg,"UPDATE desktop_access_grants SET expires_at=clock_timestamp()+interval '2.5 seconds'"+predicate)
                locker=subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec",pg.container,
                    "psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                    "BEGIN; SELECT 1 FROM desktop_access_grants"+predicate+" FOR UPDATE; SELECT pg_sleep(3.5); COMMIT;"],
                    env=pg.env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,start_new_session=True)
                try:
                    for _ in range(60):
                        # A read-only SQL transaction cannot take FOR UPDATE.
                        # Probe a separate short ordinary transaction, and
                        # require actual lock-not-available SQLSTATE.
                        probe=subprocess.run(["docker","--host","unix:///var/run/docker.sock","exec",pg.container,
                            "psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-v","VERBOSITY=verbose","-c",
                            "BEGIN; SELECT 1 FROM desktop_access_grants"+predicate+" FOR UPDATE NOWAIT; ROLLBACK;"],
                            env=pg.env,capture_output=True,text=True,timeout=5)
                        if probe.returncode:
                            assert "55P03" in probe.stderr
                            break
                        time.sleep(.03)
                    else:raise AssertionError("fixture row lock not acquired")
                    assert pg.sql("SELECT expires_at>clock_timestamp() FROM desktop_access_grants"+predicate)=="t"
                    assert call(scoped(token,who))["status"]==403
                finally:
                    try:_,err=locker.communicate(timeout=6);assert locker.returncode==0 and not err
                    except BaseException:
                        driver_uncertain.set()
                        if locker.poll() is None:
                            assert os.getpgid(locker.pid)==locker.pid and os.getsid(locker.pid)==locker.pid
                            os.killpg(locker.pid,signal.SIGTERM);locker.communicate(timeout=5)
                        raise
                assert row(token)["status"]=="expired" and row(token)["consumed_at"] is None
            # Collision budget and rollback of failing inserts.
            collision=issued(payload(body,who),original,who)
            base.write(pg,"CREATE TABLE b93_collision(attempts int,budget int); INSERT INTO b93_collision VALUES(0,0);"
                "CREATE FUNCTION b93_collide() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE n int; b int; BEGIN "
                "UPDATE b93_collision SET attempts=attempts+1 RETURNING attempts,budget INTO n,b; IF n<=b THEN "
                "NEW.token_hash='"+sha(collision)+"'; END IF; RETURN NEW; END $$;"
                "CREATE TRIGGER b93_collide BEFORE INSERT ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION b93_collide()")
            for call in (original,candidate):
                for budget,status in ((3,502),(2,200)):
                    base.write(pg,f"UPDATE b93_collision SET attempts=0,budget={budget}")
                    before=row(collision);count=int(pg.sql("SELECT count(*) FROM desktop_access_grants"))
                    result=call(payload(body,who));assert result["status"]==status
                    assert pg.sql("SELECT attempts FROM b93_collision")=="3" and row(collision)==before
                    assert int(pg.sql("SELECT count(*) FROM desktop_access_grants"))==count+(status==200)
            base.write(pg,"DROP TRIGGER b93_collide ON desktop_access_grants; DROP FUNCTION b93_collide(); DROP TABLE b93_collision")
            base.write(pg,"CREATE FUNCTION b93_fail() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic failure'; END $$;"
                "CREATE TRIGGER b93_fail BEFORE INSERT ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION b93_fail()")
            unchanged(payload(body,who),500,"internal server error")
            base.write(pg,"DROP TRIGGER b93_fail ON desktop_access_grants; DROP FUNCTION b93_fail()")
            # Immediate update and deferred commit failure must not consume.
            token=issued(payload(body,who),original,who)
            base.write(pg,"CREATE FUNCTION b93_fail() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic update failure'; END $$;"
                "CREATE TRIGGER b93_fail BEFORE UPDATE ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION b93_fail()")
            unchanged(scoped(token,who),500,"internal server error")
            base.write(pg,"DROP TRIGGER b93_fail ON desktop_access_grants; DROP FUNCTION b93_fail()")
            base.write(pg,"CREATE FUNCTION b93_fail() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic commit failure'; END $$;"
                "CREATE CONSTRAINT TRIGGER b93_fail AFTER UPDATE ON desktop_access_grants DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION b93_fail()")
            unchanged(scoped(token,who),500,"internal server error")
            base.write(pg,"DROP TRIGGER b93_fail ON desktop_access_grants; DROP FUNCTION b93_fail()")
            print("PASS dormant B93 service/Rust HTTP synthetic issuance, scope, mixed concurrency, expiry lock, collision/rollback, gate holds",flush=True)
        finally:
            failures=[]
            if instance:
                try:wire.stop(instance);wire.trace_check(instance,pg.socket)
                except BaseException as e:failures.append(e)
            try:pg.close()
            except BaseException as e:failures.append(e)
            clean["safe"]=not failures and not launch_uncertain and not driver_uncertain.is_set()
            if failures:raise RuntimeError("fixture cleanup uncertain") from failures[0]
            assert not launch_uncertain and not driver_uncertain.is_set()
        binary_check(rust,"VIDEOROLL_B93_RUST_SHA256");binary_check(driver,"VIDEOROLL_B93_DRIVER_SHA256")
        print("PASS owned Unix PG/API+driver trace/temporary cleanup",flush=True)
if __name__=="__main__":main()
