"""Isolated Rust/C publish-template settings parity (no platform calls)."""
import hashlib
import hmac
import json
import os
import pathlib
import secrets
import socket
import subprocess
import tempfile
import time
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f

SECRET=secrets.token_hex(24)
HMAC="v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
def req(port,path="/bilibili/publish/settings",method="GET",payload=None,token=None,service=False):
    key="x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"
    headers={"content-type":"application/json"}
    if token is not None: headers[key]=token
    data=json.dumps(payload).encode() if method=="PUT" else None
    try: r=urlopen(Request(f"http://127.0.0.1:{port}"+("" if service else "/api/v1")+path,data=data,headers=headers,method=method),timeout=20)
    except HTTPError as e:r=e
    with r:
        body=r.read()
        try:val=json.loads(body)
        except ValueError:val=body.decode(errors="replace")
        return r.status,val

def start(binary,root,db,service,extra_env=None):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0)); port=sock.getsockname()[1]
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",INTERNAL_API_SECRET=SECRET,**(extra_env or {}))
    log=(root/(binary.name+("-service" if service else "-api")+".log")).open("wb")
    args=[str(binary),"service","bilibili-publisher"] if service else [str(binary),"api"]
    proc=subprocess.Popen(args,env=env,stdout=log,stderr=log)
    for _ in range(160):
        if proc.poll() is not None:
            log.close();raise RuntimeError((root/(binary.name+("-service" if service else "-api")+".log")).read_text()[-2000:])
        try:
            if req(port,"/health",service=service)[0]==200:return proc,log,port
        except OSError:pass
        time.sleep(.1)
    f.stop((proc,log,port));raise RuntimeError("startup timeout")

def state():
    return f.sql("SELECT jsonb_build_object('value',value_json,'version',version)::text FROM app_settings WHERE key='bilibili.publish'")
def seed(value):
    f.sql("DELETE FROM app_settings WHERE key='bilibili.publish'")
    if value is not None:
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('bilibili.publish',"+f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb,7)")

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-bili-settings-") as tmp:
        root=pathlib.Path(tmp); instances=[]
        try:
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(start(binary,root,db,service))
            for service in (False,True):
                ports=[p[2] for p in instances[(2 if service else 0):(4 if service else 2)]]
                token=HMAC if service else f.TOKEN
                seed(None)
                for bad in (None,"bad"):
                    a,b=[req(p,token=bad,service=service) for p in ports]
                    assert a[0]==b[0] and a[0] in (401,403),(a,b)
                # Equal errors or two no-op writes must not pass as migration evidence.
                for port in ports:
                    seed({"upload_workers": 1})
                    before = state()
                    status, _ = req(port, token=token, service=service)
                    assert status == 200 and state() == before, (service, status)
                    status, _ = req(port, method="PUT", payload={"upload_workers": 6},
                                    token=token, service=service)
                    assert status == 200, (service, status)
                    updated = json.loads(state())
                    assert updated["version"] == 8 and updated["value"]["upload_workers"] == 6, updated
                    status, _ = req(port, method="PUT", payload={"upload_workers": 0},
                                    token=token, service=service)
                    assert status == 400 and json.loads(state()) == updated, (service, status)
                cases=[
                    (None,[("GET",None),("PUT",{}),("PUT",{"upload_workers":6,"ai_activity_enabled":True}),
                          ("PUT",{"subtitle_sync_enabled":False}),("PUT",{"default_meta":{"title":"  测试  ","tid":23,"tag":"科学，猫,猫","copyright":2,"source":" https://example.test ","extra":{"a":1}}}),("GET",None)]),
                    ({"keep_me":{"foo":"bar"},"default_meta":{"tags":["videoroll"]},"upload_workers":99},
                         [("GET",None),("PUT",{"upload_workers":1}),("GET",None)]),
                    ({"default_meta":{"title":"","tags":[3]},"upload_workers":"3","subtitle_sync_enabled":"false"},
                         [("GET",None),("PUT",{"default_meta":{"tags":[1," 科学 ","猫","科学",None]}}),("GET",None)]),
                    ([],[("GET",None),("PUT",{}),("GET",None)]),
                    ({},[("PUT",{"upload_workers":0}),("PUT",{"upload_workers":9}),("PUT",{"upload_workers":"4"}),("PUT",{"default_meta":{"title":""}}),("PUT",{"default_meta":{"copyright":2,"source":""}}),("PUT",{"default_meta":{"tags":list(map(str,range(11)))}}),("PUT",{"default_meta":{"recreate":0}}),("PUT",{"default_meta":None,"upload_workers":None}),("PUT",{"version":1,"force":False}),("PUT",{"default_meta":{"title":""},"upload_workers":9}),("PUT",{"default_meta":{"title":""},"subtitle_sync_enabled":123}),("PUT",{"default_meta":{"title":"valid","extra\\u0000suffix":1}}),("GET",None)])]
                for initial,ops in cases:
                    outputs=[]
                    for p in ports:
                        seed(initial); result=[]
                        for method,body in ops:result.append((req(p,method=method,payload=body,token=token,service=service),state()))
                        outputs.append(result)
                    for (method,body),a,b in zip(ops,*outputs):
                        assert a[0][0]==b[0][0] and a[1]==b[1],(service,method,body,a,b)
                        if a[0][0]!=422:assert a[0][1]==b[0][1],(service,method,body,a,b)
                print("PASS Bilibili settings", "standalone HMAC" if service else "orchestrator",flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
