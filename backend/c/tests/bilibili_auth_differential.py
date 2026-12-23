"""Bilibili credential flags/update parity; isolated fixture only, no network requests."""
import http.client, json, pathlib, subprocess, tempfile
from cryptography.fernet import Fernet
import bilibili_settings_differential as b
import source_recovery_differential as f

PATH="/bilibili/auth/settings"
def seed(value):
    f.sql("DELETE FROM app_settings WHERE key='bilibili.auth'")
    if value is not None:
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('bilibili.auth',"+f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb,7)")

def state():
    return f.sql("SELECT jsonb_build_object('value',value_json,'version',version)::text FROM app_settings WHERE key='bilibili.auth'")
def raw_request(port,service,token,body,content_type):
    headers={("x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"):token}
    if content_type is not None:headers["content-type"]=content_type
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=10)
    try:
        conn.request("PUT",("" if service else "/api/v1")+PATH,body,headers)
        r=conn.getresponse()
        raw=r.read()
        assert b"synthetic-first" not in raw and b"synthetic-second" not in raw and b"synthetic-only" not in raw
        return r.status,raw
    finally:conn.close()

def raw_cases(ports,service,token):
    requests=[
        (b'{"cookie":"synthetic-first","cookie":"synthetic-second"}',"application/json",422),
        (b'{"sessdata":"synthetic-first","sessdata":null}',"application/json",422),
        (b'{"bili_jct":null,"bili_jct":"synthetic-second"}',"application/json",422),
        (b'{"cookie":"synthetic-first","\\u0063ookie":"synthetic-second"}',"application/json",422),
        (b'{"cookie":null,"cookie":null}',"application/json",422),
        (b'{"other":1,"other":2,"cookie":"synthetic-only"}',"application/json",200),
        (b'{"cookie":',"application/json",400),
        (b'{"cookie":"synthetic-only"', "application/json",400),
        (b'{"cookie":"synthetic-only"}',None,415),
        (b'{"cookie":"synthetic-only"}',"text/json",415),
        (b'{"cookie":"synthetic-only"}',"application/vnd.test+json",200),
        (b'{"cookie":"synthetic-only"}',"application/json; charset=utf-8",200),
        (b'{"cookie":"synthetic-only"}','application/json; charset="utf-8"',200),
        (b'{"cookie":"synthetic-only"}',"application/json; garbage",415),
        (b'{"cookie":"synthetic-only"}',"application/json; charset=",200),
        (b'["synthetic-only",null,null]',"application/json",200),
        (b'[null,null,null]',"application/json",200),
        (b'[]',"application/json",422),
        (b'[null,null,null,null]',"application/json",400)]
    for i,(body,mime,expected) in enumerate(requests):
        persisted=[]
        for port in ports:
            seed({"keep":1});before=state()
            status,raw=raw_request(port,service,token,body,mime)
            assert status==expected,("raw status",service,i,status,expected)
            after=state()
            if status!=200:assert before==after,("raw error changed state",service,i)
            persisted.append((after,json.loads(raw) if status==200 else None))
        assert persisted[0]==persisted[1],("raw values differ",service,i)
    print("PASS Bilibili auth raw duplicate keys, MIME, malformed and positional DTO boundary",service,flush=True)

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-bili-auth-") as tmp:
        root=pathlib.Path(tmp);instances=[]
        key=Fernet.generate_key()
        key_path=root/"fernet.key";key_path.write_bytes(key);key_path.chmod(0o600)
        encrypted=Fernet(key).encrypt(b"SESSDATA=fixture-legacy; bili_jct=fixture-csrf").decode()
        wrong=Fernet(Fernet.generate_key()).encrypt(b"fixture-incorrect-key").decode()
        try:
            for service in (False,True):
                for binary in (f.RUST,f.C):
                    instances.append(b.start(binary,root,db,service,{"VIDEOROLL_FERNET_KEY_PATH":str(key_path)}))
            for service in (False,True):
                ports=[p[2] for p in instances[(2 if service else 0):(4 if service else 2)]]
                token=b.HMAC if service else f.TOKEN
                seed(None)
                for bad in (None,"bad"):
                    for method,payload in (("GET",None),("PUT",{"cookie":"fixture-unapproved"})):
                        a,c=[b.req(p,path=PATH,method=method,payload=payload,token=bad,service=service) for p in ports]
                        assert a[0]==c[0] and a[0] in (401,403)
                        assert not state()
                cases=[
                    (None,[("GET",None),("PUT",{}),("PUT",{"cookie":" Cookie: SESSDATA=fixture-sess;\r\nbili_jct=fixture-jct "}),("GET",None),
                          ("PUT",{"cookie":"other=x"}),("GET",None),("PUT",{"sessdata":"","bili_jct":""}),("GET",None),
                          ("PUT",{"cookie":""}),("GET",None)]),
                    ({"keep_me":{"foo":"bar"},"sessdata_enc":"dbplain:v1:fixture-old","bili_jct_enc":"dbplain:v1:fixture-old-jct"},
                         [("GET",None),("PUT",{"cookie":"SESSDATA=first; SESSDATA=; bili_jct=second; bili_jct=last","sessdata":"  new  "}),("GET",None),
                          ("PUT",{"cookie":None,"extra":"ignored"}),("PUT",{"cookie":"\tbad\tvalue"}),("PUT",{"sessdata":"fixture\rsecret"}),
                          ("PUT",{"cookie":"x"*16385}),("PUT",{"bili_jct":321}),("GET",None)]),
                    ([],[("GET",None),("PUT",{}),("GET",None)]),
                    ({"cookie_enc":encrypted},[("GET",None),("PUT",{}),("GET",None),("PUT",{"cookie":""})]),
                    ({"cookie_enc":wrong},[("GET",None),("PUT",{}),("PUT",{"cookie":""}),("GET",None)]),
                    ({"cookie_enc":"dbplain:v1:bad\nnewline"},[("GET",None),("PUT",{}),("PUT",{"cookie":""}),("GET",None)]),
                    ({"cookie_enc":"SESSDATA=fixture-plain; bili_jct=fixture-plain-jct"},[("GET",None),("PUT",{"bili_jct":"fallback"}),("GET",None)])]
                for initial,ops in cases:
                    outputs=[]
                    for p in ports:
                        seed(initial); result=[]
                        for method,body in ops:
                            response=b.req(p,path=PATH,method=method,payload=body,token=token,service=service)
                            if response[0]==200:assert set(response[1])=={"cookie_set","sessdata_set","bili_jct_set"} and all(isinstance(v,bool) for v in response[1].values())
                            result.append((response,state()))
                        outputs.append(result)
                    for i,(a,c) in enumerate(zip(*outputs)):
                        assert a[0][0]==c[0][0] and a[1]==c[1],("state/status mismatch",service,i,a[0][0],c[0][0])
                        if a[0][0]!=422:assert a[0][1]==c[0][1],("response mismatch",service,i,a[0][0])
                raw_cases(ports,service,token)
                print("PASS Bilibili auth flags, update, secret compat and rollback", "standalone HMAC" if service else "orchestrator",flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
