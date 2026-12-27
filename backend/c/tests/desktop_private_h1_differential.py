#!/usr/bin/env python3
"""Compare private inherited-socket C grant issue with actual Rust HTTP.

Only synthetic cookies and the owned disposable Unix PostgreSQL fixture.
The candidate has no listener and requires its direct parent SO_PEERCRED;
therefore do not launch it through an intermediate strace/exec wrapper.
"""
import base64
from datetime import datetime,timezone,timedelta
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from uuid import uuid4, UUID

import canonical_import_presets_wire as wire
import subtitle_retranslate_completion_differential as base
from subtitle_embedding_dir_error_differential import namespace,binary_check

SECRET="desktop-grant-test-only-secret"
PASSWORD="isolated-synthetic-password-hash"
RESOURCE=str(uuid4())
ROUTE="/api/v1/desktop/grants"


def sha(s):return hashlib.sha256(s.encode()).hexdigest()
def mint(label,expires=None):
    expires=int(time.time())+1800 if expires is None else expires
    secret="v1."+hmac.new(SECRET.encode(),b"videoroll-admin-cookie:v1",hashlib.sha256).hexdigest()
    key=hashlib.sha256(f"videoroll-admin-cookie-key:v1:{secret}:{PASSWORD}".encode()).digest()
    mac=hmac.new(key,f"{label}.{expires}".encode(),hashlib.sha256).digest()
    return f"{label}.{expires}."+base64.urlsafe_b64encode(mac).decode().rstrip("=")


def original(port,body,cookies,token):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=12)
    try:
        conn.putrequest("POST",ROUTE)
        conn.putheader("x-videoroll-v2-internal-token",token)
        for cookie in cookies:conn.putheader("Cookie",cookie)
        conn.putheader("Content-Length",len(body));conn.endheaders(body)
        r=conn.getresponse();return r.status,json.loads(r.read(8192))
    finally:conn.close()


def packet(body,cookies,token,target=ROUTE,declared=None,extra=b"",send_body=True):
    cl=len(body) if declared is None else declared
    headers=(f"POST {target} HTTP/1.1\r\nHost: localhost\r\nContent-Length: {cl}\r\nConnection: close\r\n"
             f"x-videoroll-v2-internal-token: {token}\r\n").encode()
    headers+=b"".join(b"Cookie: "+v.encode()+b"\r\n" for v in cookies)
    return headers+extra+b"\r\n"+(body if send_body else b"")


def candidate(binary,root,db,marker,request,disconnect=False,expected_close=False,scope=None):
    a,b=socket.socketpair(socket.AF_UNIX,socket.SOCK_STREAM)
    c,d=socket.socketpair(socket.AF_UNIX,socket.SOCK_STREAM) if scope is not None else (None,None)
    proc=None
    env={"PATH":"/usr/bin:/bin","HOME":str(root),"LC_ALL":"C",
         "VR_DESKTOP_B93_FIXTURE_DATABASE_URL":db,"VR_DESKTOP_B93_FIXTURE_MARKER":marker}
    try:
        args=[str(binary),str(b.fileno())]+([str(d.fileno())] if d else [])
        fds=(b.fileno(),d.fileno()) if d else (b.fileno(),)
        proc=subprocess.Popen(args,env=env,pass_fds=fds,
                              stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,
                              start_new_session=True)
        b.close();a.settimeout(20)
        if c:
            d.close();c.settimeout(20)
            c.sendall(b"".join(len(x.encode()).to_bytes(2,"big")+x.encode() for x in scope));c.shutdown(socket.SHUT_WR)
        a.sendall(request)
        if disconnect:
            a.close();assert proc.wait(timeout=20) in (1,2);return None
        data=b""
        try:
            while chunk:=a.recv(4096):
                data+=chunk;assert len(data)<=8192
        except ConnectionResetError:
            # A rejected header-only request is allowed to close unread RX.
            pass
        rc=proc.wait(timeout=5)
        if expected_close:
            assert rc==1 and not data;return None
        assert rc==0
        header,raw=data.split(b"\r\n\r\n",1)
        fields=header.split(b"\r\n")
        assert b"Cache-Control: no-store" in fields and b"Connection: close" in fields
        status=int(fields[0].split()[1])
        if status==204:
            assert not raw;return status,None
        assert int(next(x.split(b":",1)[1] for x in fields if x.startswith(b"Content-Length:")))==len(raw)
        return status,json.loads(raw)
    finally:
        a.close();b.close()
        if c:c.close();d.close()
        if proc is not None:
            if proc.poll() is None:
                assert os.getpgid(proc.pid)==proc.pid and os.getsid(proc.pid)==proc.pid
                os.killpg(proc.pid,signal.SIGTERM)
                try:proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    assert os.getpgid(proc.pid)==proc.pid and os.getsid(proc.pid)==proc.pid
                    os.killpg(proc.pid,signal.SIGKILL);proc.wait(timeout=5)
            try:os.killpg(proc.pid,0)
            except ProcessLookupError:pass
            else:raise RuntimeError("owned private issuer process group remains")


def check_receipt(pg,result,cookie,before):
    status,receipt=result;assert status==200 and set(receipt)=={"token","desktop_type","resource_id","expires_at","reconnect_limit"}
    assert receipt["desktop_type"]=="login" and receipt["resource_id"]==RESOURCE and receipt["reconnect_limit"]==8
    raw=receipt["token"];assert len(raw)==43
    decoded=base64.urlsafe_b64decode(raw+"=");assert len(decoded)==32
    assert UUID(bytes=decoded[:16]).version==UUID(bytes=decoded[16:]).version==4
    token_hash=sha(raw);owner=sha("videoroll-desktop-session:v1:"+cookie)
    row=json.loads(pg.sql("SELECT to_jsonb(g)::text FROM desktop_access_grants g WHERE token_hash='"+token_hash+"'"))
    assert UUID(row["id"]).version==4 and row["token_hash"]==token_hash and row["subject"]==owner
    assert row["scope_json"]==dict(desktop_type="login",resource_id=RESOURCE,session_fingerprint=owner,reconnect_limit=8,reconnect_count=0)
    assert row["status"]=="active" and raw not in json.dumps(row)
    # SQLx stores microseconds; original wire time can carry nanoseconds.
    dt=datetime.fromisoformat(receipt["expires_at"]);stored=datetime.fromisoformat(row["expires_at"])
    assert abs((dt-stored).total_seconds())<=.000001
    assert timedelta(seconds=280)<dt-datetime.now(timezone.utc)<timedelta(seconds=301)
    base.write(pg,"DELETE FROM desktop_access_grants WHERE token_hash='"+token_hash+"'")
    assert pg.snapshot()==before


def authorize_original(port,scope,cookies,api_token,target="/api/v1/desktop/authorize"):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=12)
    try:
        conn.putrequest("GET",target)
        conn.putheader("x-videoroll-v2-internal-token",api_token)
        for name,value in zip(("X-Original-URI","X-Desktop-Grant","X-Desktop-Resource"),scope):
            if value:conn.putheader(name,value)
        for c in cookies:conn.putheader("Cookie",c)
        conn.endheaders()
        r=conn.getresponse();raw=r.read(8192)
        return r.status,json.loads(raw) if raw else None
    finally:conn.close()


def authorize_packet(cookies,target="/api/v1/desktop/authorize",extra=b""):
    return (f"GET {target} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n".encode()+
            b"".join(b"Cookie: "+c.encode()+b"\r\n" for c in cookies)+extra+b"\r\n")


def authorize_cases(pg,port,driver,root,db,marker,api_token,cookie,header,body,before):
    # Real Rust issue generates a fresh grant for each independent transition.
    # Resetting only the fixture row enables comparison against identical state.
    result=original(port,body,[header],api_token)
    assert result[0]==200
    token=result[1]["token"];key=sha(token)
    def row():
        return json.loads(pg.sql("SELECT to_jsonb(g)::text FROM desktop_access_grants g WHERE token_hash='"+key+"'"))
    def reset(count=0,limit=8,expired=False):
        base.write(pg,"UPDATE desktop_access_grants SET status='active',last_error=NULL,consumed_at=NULL,"
                      f"expires_at=now()+interval '{'-5' if expired else '250'} seconds',"
                      "scope_json=jsonb_set(jsonb_set(scope_json,'{reconnect_count}',to_jsonb("+str(count)+
                      ")), '{reconnect_limit}',to_jsonb("+str(limit)+")) WHERE token_hash='"+key+"'")
    def projection(r):
        return r["status"],r["last_error"],r["scope_json"]["reconnect_count"],r["consumed_at"] is not None
    try:
        for path,count,limit,expired,headers,want in [
            ("/social-login/index.html",0,8,False,[header],204),
            ("/social-login/websockify",0,8,False,[header],204),
            ("/social-login/websockify",7,8,False,[header],204),
            ("/social-login/websockify",8,8,False,[header],403),
            ("/social-login/websockify",-1,8,False,[header],403),
            ("/social-login/index.html",0,8,True,[header],403),
            ("/social-publish/websockify",0,8,False,[header],403),
            ("/social-login/websockify",0,8,False,[],401),
            ("/social-login/websockify",0,8,False,["videoroll_admin_device="+mint("wrong-owner")],403)]:
            scope=(path,token,RESOURCE)
            reset(count,limit,expired)
            a=authorize_original(port,scope,headers,api_token)
            expected=projection(row())
            reset(count,limit,expired)
            b=candidate(driver,root,db,marker,authorize_packet(headers),scope=scope)
            assert a==b and a[0]==want and projection(row())==expected,(a[0],b[0],want)
        reset();saved=row()
        # Raw untrusted proxy headers cannot replace the independently
        # delegated scope; missing control socket cannot authorize.
        scope=("/social-login/websockify",token,RESOURCE)
        assert candidate(driver,root,db,marker,authorize_packet([header],extra=b"X-Original-URI: /social-login/websockify\r\n"),scope=scope)[0]==400
        assert candidate(driver,root,db,marker,authorize_packet([header]))[0]==404
        assert row()==saved
        a=candidate(driver,root,db,marker,authorize_packet([header],target="/desktop/authorize"),scope=("/social-login/index.html",token,RESOURCE))
        assert a==(204,None) and projection(row())==projection(saved)
    finally:
        base.write(pg,"DELETE FROM desktop_access_grants WHERE token_hash='"+key+"'")
    assert pg.snapshot()==before


def main():
    namespace();rust=Path(os.environ["VIDEOROLL_B93_RUST"]);driver=Path(os.environ["VIDEOROLL_B93_DRIVER"])
    binary_check(rust,"VIDEOROLL_B93_RUST_SHA256");binary_check(driver,"VIDEOROLL_B93_DRIVER_SHA256")
    root=Path(tempfile.mkdtemp(prefix="vr-b93-",dir="/tmp"));identity=root.lstat();completed=False
    env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C","INTERNAL_API_SECRET":SECRET}
    pg=base.OwnedPG(root,env);instance=None
    try:
        db=pg.start();pg.verify();marker=secrets.token_hex(16);api_token=secrets.token_hex(32)
        base.write(pg,f"CREATE TABLE desktop_b93_test_guard(marker text primary key);INSERT INTO desktop_b93_test_guard VALUES('{marker}')")
        base.write(pg,"INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth',jsonb_build_object('password_hash','"+PASSWORD+"'),1) ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        work=root/"rust";work.mkdir();instance=wire.launch(rust,work,db,api_token,env)
        cookie=mint("synthetic-private-owner");header="videoroll_admin_device="+cookie
        body=json.dumps(dict(desktop_type="login",resource_id=RESOURCE)).encode()
        before=pg.snapshot()
        for cookies in ([header],["other=ignore",header]):
            check_receipt(pg,original(instance[2],body,cookies,api_token),cookie,before)
            check_receipt(pg,candidate(driver,root,db,marker,packet(body,cookies,api_token)),cookie,before)
        for raw,cookies,status in [(body,[],401),(body,["videoroll_admin_device=invalid",header],401),
                                  (b"{",[header],400),(b"x"*4097,[header],413),
                                  (b'{"desktop_type":"unknown","resource_id":"x"}',[header],400)]:
            a=original(instance[2],raw,cookies,api_token)
            b=candidate(driver,root,db,marker,packet(raw,cookies,api_token,send_body=len(raw)<=4096))
            assert a==b and a[0]==status and pg.snapshot()==before,(a[0],b[0])
        # Literal framing, no aliasing, auth before large announced body, no
        # issuance on incomplete receive or immediately queued second bytes.
        for request,status in [(packet(body,[header],api_token,target="/api/v1/desktop/%67rants"),404),
            (packet(body,[header],api_token,target="/api/v1/desktop/x/../grants"),404),
            (packet(body,[header],api_token,extra=b"Content-Length: 1\r\n"),400),
            (packet(body,[],api_token,declared=4097,send_body=False),401)]:
            assert candidate(driver,root,db,marker,request)[0]==status and pg.snapshot()==before
        candidate(driver,root,db,marker,packet(body,[header],api_token,declared=len(body)+20),disconnect=True)
        assert pg.snapshot()==before
        candidate(driver,root,db,marker,packet(body,[header],api_token)+b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n",expected_close=True)
        assert pg.snapshot()==before
        base.write(pg,"CREATE FUNCTION b93_h1_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture insert failure'; END;$$; CREATE TRIGGER b93_h1_fail BEFORE INSERT ON desktop_access_grants FOR EACH ROW EXECUTE FUNCTION b93_h1_fail()")
        try:
            assert candidate(driver,root,db,marker,packet(body,[header],api_token))[0]==500
            assert pg.snapshot()==before
        finally:base.write(pg,"DROP TRIGGER b93_h1_fail ON desktop_access_grants;DROP FUNCTION b93_h1_fail()")
        authorize_cases(pg,instance[2],driver,root,db,marker,api_token,cookie,header,body,before)
        completed=True
    finally:
        failures=[]
        if instance:
            try:wire.stop(instance);wire.trace_check(instance,pg.socket)
            except BaseException as e:failures.append(e)
        if pg.container:
            try:pg.close()
            except BaseException as e:failures.append(e)
        current=root.lstat()
        if completed and not failures and (current.st_dev,current.st_ino)==(identity.st_dev,identity.st_ino):shutil.rmtree(root)
        if failures:raise failures[0]
    binary_check(rust,"VIDEOROLL_B93_RUST_SHA256");binary_check(driver,"VIDEOROLL_B93_DRIVER_SHA256")
    print("PASS private raw H1 issuance and delegated authorization receipt/database parity",flush=True)


if __name__=="__main__":main()
