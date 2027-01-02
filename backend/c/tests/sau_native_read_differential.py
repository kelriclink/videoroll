#!/usr/bin/env python3
"""Actual native Rust/C SAU read-only standalone health/account fixture.
No real accounts, credentials, check/login/publish/outbox/browser; no external.
Disposable full-schema PG18, random local ports. Mutations use disabled
execution settings so this suite can exercise admission refusals.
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
def raw_http(port,path,method="GET",token=None):
    """Raw synthetic HTTP wire (urllib rejects embedded header NUL itself)."""
    payload=(f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n").encode()
    if token is not None:payload+=b"x-videoroll-internal-token: "+token+b"\r\n"
    raw=b""
    with socket.create_connection(("127.0.0.1",port),timeout=2) as peer:
        try:
            peer.sendall(payload+b"\r\n")
            while True:
                part=peer.recv(4096)
                if not part:break
                raw+=part
        except (ConnectionResetError,BrokenPipeError,TimeoutError):
            pass
    if b"\r\n\r\n" not in raw:
        return None,{},raw
    head,body=raw.split(b"\r\n\r\n",1)
    lines=head.split(b"\r\n");status=int(lines[0].split()[1])
    headers=dict((k.lower(),v.strip()) for k,v in (line.split(b":",1) for line in lines[1:] if b":" in line))
    return status,headers,body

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

def timestamp_qualification(root,bases,ports):
    """Only synthetic rows; one-statement filtered aggregate must not leak partial DTO."""
    old=snapshot()
    hold=json_response(503,{"detail":"service unavailable: account timestamp exceeds qualified conversion bounds"})
    failure=json_response(500,{"detail":"internal server error"})
    def add(platform,first=None,second=None):
        id=str(uuid4())
        def ts(v):return f.literal(v) if v is not None else "NULL"
        f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,last_checked_at,rotated_at) VALUES('{id}','{platform}','timestamp-{id}',{f.literal(SECRET_SENTINEL)},{ts(first)},{ts(second)})")
        return id
    def remove(id):f.sql(f"DELETE FROM accounts WHERE id='{id}'")
    def rust_invalid(path):
        log_path=root/f"{RUST.name}.log"
        prior=log_path.read_text(errors="replace").count("panicked")
        try:
            out=call(bases[0],path,headers=AUTH)
        except (RemoteDisconnected,ConnectionResetError):
            # SQLx/Chrono may panic on infinity/out-of-range, closing only
            # this HTTP connection. C deliberately emits safe 500 instead.
            log=log_path.read_text(errors="replace")
            assert log.count("panicked")>prior
        else:assert out==failure,out
        assert call(bases[0],"/health")==json_response(200,HEALTH)
    # All valid including exact fractional precision, UTC boundary and null.
    for first,second in ((None,None),("0001-01-01 00:00:00+00","9999-12-31 23:59:59.123456+00"),
                         ("9999-12-31 23:59:59.123+00","0001-01-01 00:00:00+00")):
        id=add("douyin",first,second);before=snapshot()
        a,b=compare(ports,"/accounts?platform=douyin",AUTH)
        assert a==b and a.status==200 and len([x for x in a.body if x["id"]==id])==1
        assert snapshot()==before;remove(id)
    # Invalid excluded rows never influence selected social platform aggregate.
    excluded=add("bilibili","infinity","294000-01-01")
    before=snapshot()
    a,b=compare(ports,"/accounts",AUTH);assert a==b and a.status==200
    assert snapshot()==before;remove(excluded)
    for bad in ("infinity","-infinity","294000-01-01 00:00:00+00"):
        for col in (0,1):
            values=[None,None];values[col]=bad
            id=add("douyin",*values);before=snapshot()
            rust_invalid("/accounts");rust_invalid("/accounts?platform=douyin")
            assert call(bases[1],"/accounts",headers=AUTH)==failure
            assert call(bases[1],"/accounts?platform=douyin",headers=AUTH)==failure
            assert call(bases[1],"/accounts?platform=douyin","HEAD",AUTH).status==500
            a,b=compare(ports,"/accounts?platform=kuaishou",AUTH);assert a==b and a.status==200
            assert call(bases[1],"/accounts").status==401
            assert snapshot()==before;remove(id)
    for valid_unqualified in ("10000-01-01 00:00:00+00","0001-01-01 00:00:00+00 BC"):
        for col in (0,1):
            values=[None,None];values[col]=valid_unqualified
            id=add("douyin",*values);before=snapshot()
            a=call(bases[0],"/accounts?platform=douyin",headers=AUTH);assert a.status==200
            assert call(bases[1],"/accounts?platform=douyin",headers=AUTH)==hold
            assert call(bases[1],"/accounts",headers=AUTH)==hold
            assert call(bases[1],"/accounts","HEAD",AUTH).status==503
            a,b=compare(ports,"/accounts?platform=xiaohongshu",AUTH);assert a==b and a.status==200
            assert snapshot()==before;remove(id)
    # Severity must be ordered by decode validity, not numeric HTTP code.
    both=add("douyin","infinity","10000-01-01");other=add("kuaishou","10000-01-01",None)
    before=snapshot()
    assert call(bases[1],"/accounts",headers=AUTH)==failure
    assert call(bases[1],"/accounts?platform=douyin",headers=AUTH)==failure
    assert call(bases[1],"/accounts?platform=kuaishou",headers=AUTH)==hold
    assert snapshot()==before;remove(both);remove(other)
    # Qualified empty filtered set remains [] even if other rows are malformed.
    id=add("douyin","infinity",None)
    f.sql("UPDATE accounts SET platform='bilibili' WHERE platform='xiaohongshu'")
    try:
        before=snapshot()
        a,b=compare(ports,"/accounts?platform=xiaohongshu",AUTH);assert a==b==json_response(200,[])
        assert snapshot()==before
    finally:
        # Initial Bili account is named Bili; only original social xiaohongshu
        # row was temporarily reassigned in this disposable fixture.
        f.sql("UPDATE accounts SET platform='xiaohongshu' WHERE platform='bilibili' AND name='小红书'")
        remove(id)
    assert snapshot()==old
    print("PASS single-statement account timestamp qualification: valid null/year bounds, invalid safe500/hold503, filtered isolation and severity priority",flush=True)

def session_qualification(root,bases,ports):
    """Whole stored Value qualification in PG; no additional raw field returns."""
    old=snapshot()
    hold=json_response(503,{"detail":"service unavailable: login session JSONB or timestamp exceeds qualified conversion bounds"})
    fail=json_response(500,{"detail":"internal server error"})
    req={"platform":"douyin","account_name":"fixture","browser_url":"/social-login/test","snapshot":SECRET_SENTINEL}
    res={"state":"running","message":"fixture","private":SECRET_SENTINEL}
    def js(v):return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"
    def add(request_json=None,result_json=None,engine="rust-sau-login",created="2026-01-01 00:00:00+00",finished=None):
        id=str(uuid4())
        finished=f.literal(finished) if finished else "NULL"
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,created_at,completed_at) VALUES('{id}','qualified:{id}','{engine}','completed',{request_json if request_json is not None else js(req)},{result_json if result_json is not None else js(res)},{f.literal(created)},{finished})")
        return id
    def remove(id):f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
    def path(id):return "/login-sessions/"+id
    def assert_no_change(before):assert snapshot()==before
    def rust_invalid(p):
        log=root/f"{RUST.name}.log";prior=log.read_text(errors="replace").count("panicked")
        try:out=call(bases[0],p,headers=AUTH)
        except (RemoteDisconnected,ConnectionResetError):
            assert log.read_text(errors="replace").count("panicked")>prior
        else:assert out==fail,out
        assert call(bases[0],"/health")==json_response(200,HEALTH)
    def paired_valid(id):
        before=snapshot();a,b=compare(ports,path(id),AUTH)
        assert a==b and a.status==200 and set(a.body)=={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
        assert SECRET_SENTINEL not in str(a.body) and SECRET_SENTINEL not in str(b.body)
        assert_no_change(before);remove(id)
    def paired_bad(id,expected,original_bad=True):
        before=snapshot();p=path(id)
        if original_bad:rust_invalid(p)
        else:assert call(bases[0],p,headers=AUTH).status==200
        assert call(bases[1],p,headers=AUTH)==expected
        assert call(bases[1],p,"HEAD",AUTH).status==expected.status
        assert call(bases[1],p).status==401
        assert_no_change(before);remove(id)
    # Null/scalar/array JSONB and DTO state fallback are valid serde Values.
    for rq,rs in ((js(req),"NULL"),("'null'::jsonb","'null'::jsonb"),("'true'::jsonb","'false'::jsonb"),
                  ("'[]'::jsonb","'[1,2]'::jsonb"),(js({"platform":{"nested":"fixture"},"account_name":1,"browser_url":False}),js({"state":1,"message":{"nested":[1,2]}})),
                  (js({"ignored":[-(2**63),2**64-1],"account_name":"escaped \" brace ]"}),js(res))):
        paired_valid(add(rq,rs))
    for created,finished in (("0001-01-01 00:00:00+00","9999-12-31 23:59:59.123456+00"),
                             ("9999-12-31 23:59:59.123+00","0001-01-01 00:00:00+00")):
        paired_valid(add(created=created,finished=finished))
    # Outer object + N arrays: 127 containers valid, 128 invalid.
    for field in (0,1):
        for n in (126,127):
            payload=f"jsonb_build_object('ignored',(repeat('[',{n})||'0'||repeat(']',{n}))::jsonb)"
            vals=[None,None];vals[field]=payload
            id=add(*vals)
            if n==126:paired_valid(id)
            else:paired_bad(id,fail)
        for numeric in ("1e309","-2e308"):
            vals=[None,None];vals[field]=f"jsonb_build_object('ignored','{numeric}'::jsonb)"
            paired_bad(add(*vals),fail)
        for numeric in ("1.5","18446744073709551616","-9223372036854775809"):
            vals=[None,None];vals[field]=f"jsonb_build_object('ignored','{numeric}'::jsonb)"
            paired_bad(add(*vals),hold,False)
        for length in (262142,262143):
            vals=[None,None];vals[field]=f"to_jsonb(repeat('x',{length}))"
            id=add(*vals)
            column=("request_json","result_json")[field]
            assert f.sql(f"SELECT octet_length({column}::text) FROM operation_inbox WHERE id='{id}'")==str(length+2)
            if length==262142:paired_valid(id)
            else:paired_bad(id,hold,False)
    for stamp in ("infinity","-infinity","294000-01-01 00:00:00+00"):
        paired_bad(add(created=stamp),fail)
        paired_bad(add(finished=stamp),fail)
    for stamp in ("10000-01-01 00:00:00+00","0001-01-01 00:00:00+00 BC"):
        paired_bad(add(created=stamp),hold,False)
        paired_bad(add(finished=stamp),hold,False)
    # Invalid data in the other bounded root or timestamp dominates a hold.
    paired_bad(add("jsonb_build_object('ignored',1.5)","jsonb_build_object('ignored','1e309'::jsonb)"),fail)
    paired_bad(add("jsonb_build_object('ignored',repeat('x',262145))","jsonb_build_object('ignored','1e309'::jsonb)"),fail)
    paired_bad(add("jsonb_build_object('ignored',1.5)",finished="infinity"),fail)
    # Filter before qualification, even if a foreign row has invalid values.
    id=add("jsonb_build_object('ignored','1e309'::jsonb)",engine="rust-sau-check",created="infinity");before=snapshot()
    a,b=compare(ports,path(id),AUTH);assert a==b==json_response(404,{"detail":"resource not found: login session not found"})
    assert_no_change(before);remove(id)
    assert snapshot()==old
    print("PASS login GET same-snapshot full JSONB/Chrono guard, private fields remain in DB, safe errors and qualified DTO parity",flush=True)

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
            session_ids=[str(uuid4()) for _ in range(5)]
            for i,sid in enumerate(session_ids):
                req={"platform":"douyin","account_name":"合成账户","browser_url":"/social-login/synthetic?v=1","snapshot":SECRET_SENTINEL} if i!=3 else {}
                result=[{"state":"starting","message":None,"private":SECRET_SENTINEL},
                        {"state":"succeeded","message":"合成完成"},None,
                        {"state":12,"message":{"synthetic":True}},{}][i]
                engine="rust-sau-check" if i==4 else "rust-sau-login"
                completed="NULL" if i==0 else "TIMESTAMPTZ '2026-01-02 03:04:05.123456+00'"
                f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,created_at,completed_at) VALUES ('{sid}','synthetic-login:{sid}','{engine}','{('pending' if i==0 else 'completed')}',{f.literal(json.dumps(req))}::jsonb,{f.literal(json.dumps(result)) if result is not None else 'NULL'}::jsonb,TIMESTAMPTZ '2026-01-01 03:04:05.123+08',{completed})")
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
                # Exact-length auth cannot accept valid-token prefix +
                # embedded NUL/suffix, nor oversized custom headers. Only
                # parser-level rejection/disconnect is an acceptable variance.
                for bad_token in (TOKEN.encode()+b"\x00suffix",TOKEN.encode()+b"suffix",
                                  b"\x00"+TOKEN.encode(),TOKEN.encode()+b"x"*8192):
                    status,_,body=raw_http(ports[1],"/accounts",token=bad_token)
                    assert status is None or status in (400,401,403,431),("malformed token accepted",status)
                    assert b"check_state" not in body and b"FAKE-CREDENTIAL" not in body
                assert raw_http(ports[1],"/accounts",token=TOKEN.encode())[0]==200
                # Real Rust HEAD wire suppresses error representation bytes,
                # but preserves GET content type and length.
                for path,header,status in (("/accounts",None,401),("/accounts",b"wrong",403),
                    ("/accounts?platform=wrong",TOKEN.encode(),400),
                    ("/accounts?platform=douyin&platform=kuaishou",TOKEN.encode(),400)):
                    a,b=[raw_http(p,path,"HEAD",header) for p in ports]
                    assert a[0]==b[0]==status and a[2]==b[2]==b"", (path,a,b)
                    assert a[1][b"content-type"]==b[1][b"content-type"]
                    assert a[1][b"content-length"]==b[1][b"content-length"],(path,a,b)
                print("PASS raw malformed HMAC rejection and HEAD error representation parity",flush=True)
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
                timestamp_qualification(root,bases,ports)
                # Native session GET reads durable status even with login runtime disabled.
                # No snapshot, private result, or synthetic credential may escape.
                for sid in session_ids[:4]:
                    path="/login-sessions/"+sid
                    a,b=compare(ports,path,AUTH);assert a==b and a.status==200,(path,a,b)
                    assert set(a.body)=={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
                    assert SECRET_SENTINEL not in str(a.body) and "FAKE-CREDENTIAL-MUST-NOT-LEAK" not in str(b.body)
                    assert compare(ports,path+"?unknown=1",AUTH)==(a,b)
                    for base in bases:assert call(base,path,"HEAD",AUTH)==Response(200,"application/json",b"",())
                for suffix in (session_ids[0].upper(),session_ids[0].replace("-",""),"%7B"+session_ids[0]+"%7D","urn:uuid:"+session_ids[0]):
                    a,b=compare(ports,"/login-sessions/"+suffix,AUTH)
                    assert a==b and a.status==200,(suffix,a,b)
                for suffix in (session_ids[4],str(uuid4()),"bogus",session_ids[0]+"%3Fsuffix"):
                    a,b=compare(ports,"/login-sessions/"+suffix,AUTH)
                    assert a==b and a.status in (400,404),(suffix,a,b)
                for header,status in (({},401),({"x-videoroll-internal-token":"wrong"},403)):
                    a,b=compare(ports,"/login-sessions/bogus",header);assert a==b and a.status==status
                for p in ports:
                    status,_,_=raw_http(p,"/login-sessions/"+session_ids[0]+"%00suffix",token=TOKEN.encode())
                    assert status!=200,(p,status)
                assert snapshot()==before
                print("PASS native read-only login session DTO, filter, UUID, HMAC, no mutation",flush=True)
                session_qualification(root,bases,ports)
                # Original recheck's disabled gate precedes all DB/credential
                # work, even for unknown/inactive/wrong-platform accounts.
                disabled=json_response(409,{"detail":"conflict: native SAU account check worker not explicitly enabled"})
                for suffix in (*ids,str(uuid4()),ids[0].upper(),ids[0].replace("-",""),"%7B"+ids[0]+"%7D","urn:uuid:"+ids[0]):
                    path=f"/accounts/{suffix}/check"
                    for base in bases:
                        assert call(base,path,"POST",AUTH,b"")==disabled
                        assert call(base,path+"?ignored=1","POST",AUTH,b"")==disabled
                for suffix in ("bogus",ids[0]+"%3Fsuffix","%E7%A7%91%E6%8A%80"):
                    path=f"/accounts/{suffix}/check"
                    a,b=[call(base,path,"POST",AUTH,b"") for base in bases]
                    assert a==b and a.status==400,(path,a,b)
                    for header,status in (({},401),({"x-videoroll-internal-token":"wrong"},403)):
                        a,b=[call(base,path,"POST",header,b"") for base in bases];assert a==b and a.status==status
                for p in ports:
                    status,_,_=raw_http(p,f"/accounts/{ids[0]}%00suffix/check","POST",TOKEN.encode())
                    assert status not in (200,409),(p,status)
                assert snapshot()==before
                print("PASS disabled native SAU recheck exact no-effect UUID validation and auth",flush=True)
                # Axum Multipart extracts only the header; its lazy body is
                # untouched by disabled import. Never send a credential body.
                invalid_boundary=Response(400,"text/plain; charset=utf-8",b"Invalid `boundary` for `multipart/form-data` request",())
                canonical_media=("multipart/form-data; boundary=fixture","multipart/form-data;boundary=fixture-123_ABC",'multipart/form-data; boundary="fixture-abc"',"Multipart/Form-Data; BOUNDARY=fixture",
                                 'multipart/form-data; charset=utf-8; boundary="a;b c"; foo=bar',
                                 'multipart/form-data; boundary=a.b!', 'multipart/form-data; boundary=',
                                 'multipart/form-data+foo; boundary=abc', 'multipart/form-data; boundary='+'x'*80)
                for platform in ("douyin","kuaishou","xiaohongshu","bilibili","unknown","%E7%A7%91%E6%8A%80"):
                    path=f"/accounts/{platform}"
                    for media in canonical_media:
                        header=dict(AUTH,**{"Content-Type":media})
                        a,b=[call(base,path+"?ignored=1","POST",header) for base in bases];assert a==b==disabled,(path,media,a,b)
                    for media in (None,"application/json","text/plain","application/x-www-form-urlencoded","multipart/form-data",
                                  'multipart/mixed; boundary=b','multipart/form-data; foo=b',
                                  'multipart/form-data; boundary="unfinished','multipart/form-data; boundary=x; invalid',
                                  'multipart/form-data; boundary =x','multipart/form-data; boundary=""'):
                        header=AUTH if media is None else dict(AUTH,**{"Content-Type":media})
                        a,b=[call(base,path,"POST",header) for base in bases];assert a==b==invalid_boundary,(path,media,a,b)
                    for token,status in ((None,401),("wrong",403)):
                        header={"Content-Type":canonical_media[0]}
                        if token is not None:header["x-videoroll-internal-token"]=token
                        a,b=[call(base,path,"POST",header) for base in bases];assert a==b and a.status==status
                # The disabled worker never reads any fields, even for repeated boundaries.
                for media in ('multipart/form-data; boundary="a b"',"multipart/form-data; boundary=a; boundary=b","multipart/form-data; boundary=a; x=y","multipart/form-data; boundary="+"a"*71):
                    for base in bases:
                        assert call(base,"/accounts/douyin","POST",dict(AUTH,**{"Content-Type":media}))==disabled
                assert snapshot()==before
                print("PASS disabled native SAU import header-only canonical/malformed MIME and auth",flush=True)
                # Account DELETE is enabled independently of browser workers.
                # Use absent/invalid IDs here to keep this read suite nonmutating.
                for suffix, expected in ((str(uuid4()), 404), ("bogus", 400)):
                    path = f"/accounts/{suffix}"
                    assert call(bases[1],path,"DELETE",AUTH).status == expected
                    assert call(bases[1],path,"DELETE").status == 401
                # The C fixture leaves browser writes disabled. Do not call Rust mutators.
                for method,path in (
                                    ("POST","/login-sessions/douyin"),
                                    ("POST","/sau/douyin/publish"),("DELETE",f"/login-sessions/{session_ids[0]}")):
                    expected = 415 if method == "POST" else 501  # missing JSON MIME vs disabled DELETE
                    result = call(bases[1],path,method,AUTH)
                    assert result.status == expected, (method,path,result)
                    assert call(bases[1],path,method).status==401
                for base in bases:
                    assert call(base,"/api/v1/tasks",headers=AUTH).status==404
                    assert call(base,"/ready",headers=AUTH).status==404
                    for method,path in (("GET",f"/accounts/{ids[0]}"),
                                        ("GET",f"/accounts/{ids[0]}/check"),
                                        ("PUT",f"/login-sessions/{session_ids[0]}"),
                                        ("GET","/sau/douyin/publish")):
                        assert call(base,path,method,AUTH).status==405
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
                            count=f.sql("SELECT count(*) FROM pg_stat_activity WHERE query LIKE 'WITH selected AS MATERIALIZED (SELECT id,platform,name,is_active,check_state,last_checked_at,last_check_message,rotated_at,%' AND wait_event_type='Lock'")
                            if count=="2":break
                            time.sleep(.02)
                        assert count=="2" and not any(j.done() for j in jobs)
                        assert request(ports[1],"/health")==json_response(200,HEALTH)
                        assert request(ports[1],"/accounts",AUTH)==json_response(503,{"detail":"social account service busy"})
                        status,headers,body=raw_http(ports[1],"/accounts","HEAD",TOKEN.encode())
                        assert status==503 and body==b"" and headers[b"content-type"]==b"application/json"
                        p.stdin.write("ROLLBACK;\n");p.stdin.flush()
                        assert all(j.result(timeout=5)==c for j in jobs)
                finally:
                    p.stdin.close();p.wait(timeout=5)
                assert snapshot()==before
                # The native session uses the same bounded read pool. One
                # locked session and one account read must saturate, not
                # block health or spawn a third worker.
                p=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                    stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                try:
                    p.stdin.write("BEGIN; LOCK TABLE accounts,operation_inbox IN ACCESS EXCLUSIVE MODE; SELECT 'held';\n");p.stdin.flush()
                    assert p.stdout.readline().strip()=="held"
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        path="/login-sessions/"+session_ids[0]
                        jobs=[pool.submit(request,ports[1],"/accounts",AUTH),pool.submit(request,ports[1],path,AUTH)]
                        deadline=time.monotonic()+2;count=None
                        while time.monotonic()<deadline:
                            count=f.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND (query LIKE 'WITH selected AS MATERIALIZED (SELECT id,platform,name,is_active,check_state,last_checked_at,last_check_message,rotated_at,%' OR query LIKE 'WITH RECURSIVE selected AS MATERIALIZED (SELECT id,request_json,result_json,created_at,completed_at %')")
                            if count=="2":break
                            time.sleep(.02)
                        assert count=="2" and not any(j.done() for j in jobs)
                        assert request(ports[1],"/health")==json_response(200,HEALTH)
                        assert request(ports[1],path,AUTH)==json_response(503,{"detail":"social account service busy"})
                        start=time.monotonic()
                        for base in bases:
                            assert call(base,f"/accounts/{ids[0]}/check","POST",AUTH,b"")==disabled
                            assert call(base,"/accounts/douyin","POST",dict(AUTH,**{"Content-Type":"multipart/form-data; boundary=fixture"}))==disabled
                        assert time.monotonic()-start<1.5
                        p.stdin.write("ROLLBACK;\n");p.stdin.flush()
                        assert jobs[0].result(timeout=5)==c
                        assert jobs[1].result(timeout=5)==request(ports[0],path,AUTH)
                finally:
                    p.stdin.close();p.wait(timeout=5)
                assert snapshot()==before
                print("PASS bounded standalone account/session reads while locked PG remains responsive; no DB change",flush=True)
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
