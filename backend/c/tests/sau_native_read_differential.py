#!/usr/bin/env python3
"""Actual native Rust/C SAU read-only standalone health/account fixture.
No real accounts, credentials, check/login/publish/outbox/browser; no external.
Disposable full-schema PG18, random local ports. C unsupported mutations 501.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib,hmac,json,os,socket,subprocess,tempfile,time
from uuid import uuid4
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from http.client import RemoteDisconnected
import source_recovery_differential as f
from http_read_contract_differential import Response,compare,exact,json_response,request

RUST=f.RUST.parent/"videoroll-sau"
SECRET="  synthetic-native-sau-read-only-secret  "
TOKEN="v1."+hmac.new(SECRET.strip().encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
AUTH={"x-videoroll-internal-token":TOKEN}
SECRET_SENTINEL="dbplain:v1:{\"cookies\":[{\"name\":\"session\",\"value\":\"FAKE-CREDENTIAL-MUST-NOT-LEAK\"}],\"origins\":[]}"
HEALTH={"status":"ok","driver":"sau"}

def command(binary):return [str(binary)] if binary==RUST else [str(binary),"service","social-publisher"]
def port(family=socket.AF_INET):
    with socket.socket(family,socket.SOCK_STREAM) as s:
        s.bind(("::1" if family==socket.AF_INET6 else "127.0.0.1",0));p=s.getsockname()[1]
        assert p not in (18080,18087);return p
def env(root,db,bind):
    return {"PATH":os.environ["PATH"],"HOME":str(root),"DATABASE_URL":db,
            "INTERNAL_API_SECRET":SECRET,"VIDEOROLL_V2_SAU_BIND":bind,
            "VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK":"false","VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN":"false",
            "VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH":"false","VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX":"false"}
def call(base,path,method="GET",headers=None,body=None):
    try:r=urlopen(Request(base+path,method=method,headers=headers or {},data=body),timeout=8)
    except HTTPError as e:r=e
    with r:
        raw=r.read();mime=r.headers.get("Content-Type")
        body=json.loads(raw) if raw and mime=="application/json" else raw
        assert "FAKE-CREDENTIAL-MUST-NOT-LEAK" not in str(body) and "storage_state" not in str(body)
        return Response(r.status,mime,body,())
def launch(binary,root,db,family=socket.AF_INET):
    p=port(family);bind=("127.0.0.1:" if family==socket.AF_INET else "[::1]:")+str(p)
    logfile=(root/f"{binary.name}.log").open("wb")
    proc=subprocess.Popen(command(binary),env=env(root,db,bind),stdout=logfile,stderr=logfile)
    base="http://"+bind
    try:
        for _ in range(100):
            assert proc.poll() is None,(binary,(root/f"{binary.name}.log").read_text()[-1000:])
            try:
                if call(base,"/health").status==200:return proc,logfile,base,p
            except OSError:pass
            time.sleep(.05)
        raise AssertionError("standalone SAU not ready")
    except BaseException:
        stop((proc,logfile,base,p));raise
def stop(item):
    p,log,_,_=item
    if p.poll() is None:p.terminate()
    try:p.wait(timeout=5)
    except subprocess.TimeoutExpired:p.kill();p.wait(timeout=3)
    log.close()
def bad(binary,root,db,**override):
    e=dict(env(root,db,"127.0.0.1:"+str(port())),**override)
    proc=subprocess.Popen(command(binary),env=e,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        out,err=proc.communicate(timeout=5)
        assert proc.returncode!=0,(binary,override,out,err)
    finally:
        if proc.poll() is None:proc.kill();proc.wait(timeout=3)
def snapshot():
    return f.sql("""SELECT jsonb_build_object('accounts',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM accounts a),
    'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
    'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),
    'publishes',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p))::text""")

def main():
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-sau-native-read-") as directory:
            root=Path(directory)
            for binary in (RUST,f.C):
                for kwargs in ({"INTERNAL_API_SECRET":"videoroll-development-internal-secret"},
                    {"INTERNAL_API_SECRET":"short"},{"VIDEOROLL_V2_SAU_BIND":"not-ip"},
                    {"VIDEOROLL_V2_SAU_BIND":"0.0.0.0:"+str(port())},
                    {"VIDEOROLL_V2_SAU_BIND":"0.0.0.0:"+str(port()),"VIDEOROLL_V2_SAU_ALLOW_CONTAINER_BIND":"TRUE"}):
                    bad(binary,root,db,**kwargs)
            for flag in ("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK","VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN",
                         "VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH","VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX"):
                bad(f.C,root,db,**{flag:"true"})
            ids=[str(uuid4()) for _ in range(5)]
            values=[]
            for id,platform,name,state,active,a,b,message in zip(ids,
                ("douyin","douyin","kuaishou","xiaohongshu","bilibili"),
                ("乙","A","短视频","小红书","Bili"),
                ("valid","unchecked","error","checking","valid"),
                ("true","false","true","true","true"),
                ("TIMESTAMPTZ '2026-01-02 03:04:05+08'","NULL","TIMESTAMPTZ '2026-01-02 03:04:05.123+00'","TIMESTAMPTZ '2026-01-02 03:04:05.123456-05'","now()"),
                ("NULL","TIMESTAMPTZ '2026-01-02 03:04:05.000001+00'","TIMESTAMPTZ '2026-01-02 03:04:05.123+00'","NULL","now()"),
                ("测试状态",None,"synthetic error","pending","Bili")):
                values.append(f"('{id}','{platform}',{f.literal(name)},{f.literal(SECRET_SENTINEL)},{active},'{state}',{a},{b},{f.literal(message) if message else 'NULL'})")
            f.sql("INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state,last_checked_at,rotated_at,last_check_message) VALUES"+",".join(values))
            before=snapshot()
            pairs=[]
            try:
                for binary in (RUST,f.C):pairs.append(launch(binary,root,db))
                ports=[x[3] for x in pairs];bases=[x[2] for x in pairs]
                exact(ports,"/health",json_response(200,HEALTH))
                for base in bases:assert call(base,"/health","HEAD")==Response(200,"application/json",b"",())
                for headers,expected in (({},json_response(401,{"detail":"internal service credentials required"})),
                    ({"x-videoroll-v2-internal-token":f.TOKEN},json_response(401,{"detail":"internal service credentials required"})),
                    ({"x-videoroll-internal-token":f.TOKEN},json_response(403,{"detail":"invalid internal service credentials"})),
                    ({"x-videoroll-internal-token":"wrong"},json_response(403,{"detail":"invalid internal service credentials"})),
                    ({"x-videoroll-internal-token":""},json_response(401,{"detail":"internal service credentials required"}))):
                    exact(ports,"/accounts",expected,headers)
                rust,c=compare(ports,"/accounts",AUTH)
                assert rust==c and rust.status==200,(rust,c)
                assert [x["platform"] for x in rust.body]==["douyin","douyin","kuaishou","xiaohongshu"]
                assert any(not x["is_active"] for x in rust.body)
                assert all(set(x)=={"id","platform","name","is_active","check_state","last_checked_at","rotated_at","last_check_message"} for x in rust.body)
                assert SECRET_SENTINEL not in str(rust.body) and "FAKE-CREDENTIAL-MUST-NOT-LEAK" not in str(c.body)
                for query in ("?platform=douyin","?platform=DOUYIN","?platform=%20douyin%20","?platform=%E3%80%80kuaishou%E3%80%80",
                              "?platform=xiaohongshu","?platform=","?platform","?unknown=whatever","?platf%6Frm=douyin"):
                    a,b=compare(ports,"/accounts"+query,AUTH);assert a==b and a.status==200,(query,a,b)
                for query in ("?platform=bilibili","?platform=unsupported","?platform=%20%20","?platform=douyin&platform=kuaishou"):
                    a,b=compare(ports,"/accounts"+query,AUTH);assert a==b and a.status==400,(query,a,b)
                # Parser-specific malformed encoded NUL may disconnect before
                # dispatch; never allow it to broaden a filtered read to all.
                for index,base in enumerate(bases):
                    try:response=call(base,"/accounts?platform=douyin%00suffix",headers=AUTH)
                    except RemoteDisconnected:assert index==1
                    else:assert response.status==400,response
                for base in bases:assert call(base,"/accounts","HEAD",AUTH)==Response(200,"application/json",b"",())
                # Other routes remain unavailable in C. DO NOT call Rust mutators.
                for method,path in (("POST","/accounts/douyin"),("POST",f"/accounts/{ids[0]}/check"),
                                    ("DELETE",f"/accounts/{ids[0]}"),("POST","/login-sessions/douyin"),
                                    ("POST","/sau/douyin/publish"),("GET",f"/login-sessions/{ids[0]}")):
                    assert call(bases[1],path,method,AUTH).status==501
                    assert call(bases[1],path,method).status==401
                for base in bases:
                    assert call(base,"/api/v1/tasks",headers=AUTH).status==404
                    assert call(base,"/ready",headers=AUTH).status==404
                assert snapshot()==before
                print("PASS Rust/C standalone SAU health, HMAC, exact account DTO/timestamps/filter/order, no fake secret leak or mutation",flush=True)
                # Hold only the disposable table lock; C DB scan must not block
                # its event loop or grow unbounded worker count.
                p=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                   stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                try:
                    p.stdin.write("BEGIN; LOCK TABLE accounts IN ACCESS EXCLUSIVE MODE; SELECT 'held';\n");p.stdin.flush()
                    assert p.stdout.readline().strip()=="held"
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        jobs=[pool.submit(request,ports[1],"/accounts",AUTH) for _ in range(2)]
                        deadline=time.monotonic()+2
                        while time.monotonic()<deadline:
                            count=f.sql("SELECT count(*) FROM pg_stat_activity WHERE query LIKE 'SELECT COALESCE(jsonb_agg(jsonb_build_object%' AND wait_event_type='Lock'")
                            if count=="2":break
                            time.sleep(.02)
                        assert count=="2" and not any(j.done() for j in jobs)
                        assert request(ports[1],"/health")==json_response(200,HEALTH)
                        assert request(ports[1],"/accounts",AUTH)==json_response(503,{"detail":"social account service busy"})
                        p.stdin.write("ROLLBACK;\n");p.stdin.flush()
                        assert all(j.result(timeout=5)==c for j in jobs)
                finally:
                    p.stdin.close();p.wait(timeout=5)
                assert snapshot()==before
                print("PASS bounded standalone account reads while locked PG remains responsive; no DB change",flush=True)
            finally:
                for item in reversed(pairs):stop(item)
            pairs=[]
            try:
                for binary in (RUST,f.C):pairs.append(launch(binary,root,db,socket.AF_INET6))
                for item in pairs:
                    assert call(item[2],"/health")==json_response(200,HEALTH)
                    assert call(item[2],"/accounts",headers=AUTH)==c
            finally:
                for item in reversed(pairs):stop(item)
            print("PASS IPv6 loopback and restart; bad startup flags/secret/bind rejected without any browser/service",flush=True)
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
