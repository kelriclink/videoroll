#!/usr/bin/env python3
"""Synthetic raw HTTP header admission; C probe never performs DB authorization."""
import base64
import hashlib
import hmac
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from uuid import uuid4
import source_recovery_differential as f
from desktop_grants_transaction_differential import SECRET,PW,mint,digest

PROBE=f.ROOT/"backend/c/.deps/cmake-debug/vr_desktop_grants_headers_fixture"
RESOURCE=str(uuid4())
def wire_cookie(raw: str):return ("Cookie: videoroll_admin_device="+raw).encode()
def signed_exp(raw_timestamp: str,sign_timestamp: str):
    secret="v1."+hmac.new(SECRET.encode(),b"videoroll-admin-cookie:v1",hashlib.sha256).hexdigest()
    key=hashlib.sha256(f"videoroll-admin-cookie-key:v1:{secret}:{PW}".encode()).digest()
    sig=base64.urlsafe_b64encode(hmac.new(key,("fixture-device."+sign_timestamp).encode(),hashlib.sha256).digest()).decode().rstrip("=")
    return "fixture-device."+raw_timestamp+"."+sig
def raw(port,path,headers):
    try:
        with socket.create_connection(("127.0.0.1",port),timeout=5) as sock:
            sock.sendall(b"GET "+path.encode()+b" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"+b"\r\n".join(headers)+b"\r\n\r\n")
            first=b""
            while b"\r\n" not in first and len(first)<1024:
                chunk=sock.recv(1024)
                if not chunk:break
                first+=chunk
            return int(first.split(b" ",2)[1]) if first.startswith(b"HTTP/") else 0
    except (ConnectionResetError,BrokenPipeError):return 0
def main():
    orig=f.env_for;f.env_for=lambda root,db:dict(orig(root,db),INTERNAL_API_SECRET=SECRET)
    expires=str(int(time.time())+1000)
    canonical=signed_exp(expires,expires);plus=signed_exp("+"+expires,expires);zero=signed_exp("000"+expires,expires)
    raw_signed=signed_exp("0"+expires,"0"+expires);space=signed_exp(" "+expires,expires)
    bad_mac=canonical[:-1]+("A" if canonical[-1]!="A" else "E")
    valid_cookies=[canonical,plus,zero]
    role_tokens={}
    try:
        db=f.initialize()
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth',jsonb_build_object('password_hash',"+f.literal(PW)+"::text),1) ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        for role in ("login","publish"):
            for i,value in enumerate(valid_cookies):
                tok=f"fixture-{role}-{i}";role_tokens[role,value]=tok
                owner=digest("videoroll-desktop-session:v1:"+value)
                scope=json.dumps({"desktop_type":role,"resource_id":RESOURCE,"session_fingerprint":owner,"reconnect_limit":8,"reconnect_count":0})
                f.sql("INSERT INTO desktop_access_grants(id,token_hash,subject,scope_json,status,expires_at) VALUES("
                    +",".join([f.literal(str(uuid4())),f.literal(digest(tok)),f.literal(owner),f.literal(scope)+"::jsonb","'active'","clock_timestamp()+interval '300 seconds'"])+")")
        with tempfile.TemporaryDirectory(prefix="vr-desktop-header-fixture-") as tmp:
            instance=f.start(f.RUST,Path(tmp),db)
            try:
                with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
                probe=subprocess.Popen([str(PROBE),str(port)],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
                try:
                    for _ in range(40):
                        try:
                            with socket.create_connection(("127.0.0.1",port),timeout=.1):break
                        except OSError:time.sleep(.1)
                    else:raise AssertionError("fixture probe unavailable")
                    before=f.sql("SELECT jsonb_agg(to_jsonb(g) ORDER BY id) FROM desktop_access_grants g")
                    equal=safe=0
                    for role in ("login","publish"):
                        tok=role_tokens[role,canonical]
                        uri=lambda value:("X-Original-URI: /social-"+role+"/vnc.html?grant="+value+"&resource="+RESOURCE).encode()
                        u=uri(tok);ck=wire_cookie(canonical)
                        fallback=[("X-Original-URI: /social-"+role+"/vnc.html").encode(),("X-Desktop-Grant: "+tok).encode(),("X-Desktop-Resource: "+RESOURCE).encode()]
                        cases=[("canonical",[ck,u],204,204),("plus normalized",[wire_cookie(plus),uri(role_tokens[role,plus])],204,204),
                            ("zeros normalized",[wire_cookie(zero),uri(role_tokens[role,zero])],204,204),
                            ("raw-sign invalid",[wire_cookie(raw_signed),u],401,401),("space timestamp",[wire_cookie(space),u],401,401),
                            ("expired",[wire_cookie(mint("old",1)),u],401,401),("bad mac",[wire_cookie(bad_mac),u],401,401),
                            ("no cookie",[u,b"Authorization: Bearer "+f.TOKEN.encode()],401,401),
                            ("unrelated first",[b"Cookie: unrelated=1",ck,u],204,204),
                            ("empty first",[b"Cookie: videoroll_admin_device=",ck,u],401,401),
                            ("wrong first",[b"Cookie: videoroll_admin_device=bad",ck,u],401,401),
                            ("valid first",[ck,b"Cookie: videoroll_admin_device=bad",u],204,204),
                            ("obs text first",[b"Cookie: unrelated=\xff",ck,u],204,204),
                            ("fallback",[ck,*fallback],204,204),("query wins",[ck,u,b"X-Desktop-Grant: bad",b"X-Desktop-Resource: bad"],204,204),
                            ("no original",[ck],403,403),("bad path",[ck,b"X-Original-URI: /admin"],403,403),
                            ("invalid resource",[ck,b"X-Original-URI: /social-login/vnc.html?grant=abc&resource=bad"],403,403),
                            ("duplicate original same",[ck,u,u],204,403),
                            ("duplicate original second bad",[ck,u,b"x-original-uri: /admin"],204,403),
                            ("duplicate original first bad",[ck,b"X-Original-URI: /admin",u],403,403),
                            ("duplicate grant first valid",[ck,*fallback,b"x-desktop-grant: bad"],204,403),
                            ("duplicate resource first valid",[ck,*fallback,b"x-desktop-resource: bad"],204,403),
                            ("duplicate ignored grant",[ck,u,b"X-Desktop-Grant: bad",b"X-Desktop-Grant: worse"],204,403),
                            ("NUL cookie",[ck+b"\0bad",u],400,401),
                            ("NUL original",[ck,u+b"\0bad"],400,403),
                            ("NUL fallback grant",[ck,*fallback[:1],fallback[1]+b"\0bad",fallback[2]],400,403)]
                        for rpath,cpath in (("/desktop/authorize","/fixture/root"),("/api/v1/desktop/authorize","/fixture/api")):
                            for name,headers,expected_r,expected_c in cases:
                                r=raw(instance[2],rpath,headers);c=raw(port,cpath,headers)
                                assert (r,c)==(expected_r,expected_c),(name,role,r,c,expected_r,expected_c)
                                if r==c:equal+=1
                                else:
                                    assert c>=400
                                    safe+=1
                    assert f.sql("SELECT jsonb_agg(to_jsonb(g) ORDER BY id) FROM desktop_access_grants g")==before
                    print(f"PASS: {equal} exact raw synthetic header cases, {safe} explicit fail-closed divergences, both Rust route aliases and login/publish; no DB state changed")
                finally:
                    probe.terminate()
                    try:probe.wait(timeout=5)
                    except subprocess.TimeoutExpired:probe.kill();probe.wait()
            finally:f.stop(instance)
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
