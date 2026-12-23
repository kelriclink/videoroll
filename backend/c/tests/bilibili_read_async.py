"""Deterministic local-only availability and cancellation for Bilibili metadata."""
import concurrent.futures,http.client,json,pathlib,subprocess,tempfile,threading,time
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import bilibili_settings_differential as b
import bilibili_auth_differential as a
import source_recovery_differential as f

class Mock(BaseHTTPRequestHandler):
    def do_GET(self):
        with self.server.lock:
            gate=self.server.gate
            self.server.calls+=1
            self.server.arrived.set()
        if self.headers.get("Cookie")!="SESSDATA=synthetic-async":
            self.send_response(403);self.end_headers();return
        if gate is not None:gate.wait(30)
        raw=json.dumps({"code":0,"data":{"mid":1,"uname":"mock","typelist":[{"id":1,"name":"test"}]}}).encode()
        try:
            self.send_response(200);self.send_header("Content-Length",str(len(raw)));self.end_headers();self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
    def log_message(self,*args):pass

def hold(server):
    with server.lock:
        gate=threading.Event();server.gate=gate;server.arrived.clear()
        return gate

def immediate(server):
    with server.lock:server.gate=None

def health(port,service,token):
    started=time.monotonic()
    status,_=b.req(port,path="/health",token=token,service=service)
    assert status==200 and time.monotonic()-started<1.5,("health stalled",service,time.monotonic()-started)

def disconnect(port,service,token,path):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=2)
    key="x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"
    conn.request("GET",("" if service else "/api/v1")+path,headers={key:token})
    return conn

def main():
    db=f.initialize()
    server=ThreadingHTTPServer(("127.0.0.1",0),Mock)
    server.lock=threading.Lock();server.gate=None;server.arrived=threading.Event();server.calls=0
    worker=threading.Thread(target=server.serve_forever,daemon=True);worker.start()
    gates=[]
    with tempfile.TemporaryDirectory(prefix="vr-bili-async-") as tmp:
        root=pathlib.Path(tmp)
        env={"VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK":"true","VIDEOROLL_V2_TEST_BILIBILI_BASE":f"http://127.0.0.1:{server.server_address[1]}"}
        a.seed({"cookie_enc":"dbplain:v1:SESSDATA=synthetic-async"});before=a.state()
        try:
            for service in (False,True):
                instance=b.start(f.C,root,db,service,env);proc,log,port=instance
                token=b.HMAC if service else f.TOKEN
                path="/bilibili/auth/me";categories="/bilibili/archive/types"
                try:
                    gate=hold(server);gates.append(gate)
                    calls_before=server.calls
                    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                        pending=pool.submit(b.req,port,path=path,token=token,service=service)
                        assert server.arrived.wait(5),"mock not reached"
                        try:
                            for _ in range(3):health(port,service,token)
                            t=time.monotonic()
                            status,_=b.req(port,path=categories,token=token,service=service)
                            assert status==503 and time.monotonic()-t<1.5,("saturation",service,status)
                            assert server.calls==calls_before+1
                        finally:gate.set()
                        result=pending.result(timeout=5)
                        assert result==(200,{"mid":1,"uname":"mock","userid":None,"sign":None,"rank":None}),result
                    print("PASS slow upstream isolates event loop and bounded capacity",service,flush=True)
                    gate=hold(server);gates.append(gate)
                    conn=disconnect(port,service,token,path)
                    assert server.arrived.wait(5),"disconnect mock not reached"
                    conn.close()
                    immediate(server)
                    until=time.monotonic()+5
                    try:
                        while True:
                            health(port,service,token)
                            status,result=b.req(port,path=categories,token=token,service=service)
                            if status==200:break
                            assert status==503 and time.monotonic()<until,("cancelled slot not released",status)
                            time.sleep(.1)
                        assert result=={"typelist":[{"id":1,"name":"test","children":[]}]}
                        assert not gate.is_set(),"old blocked upstream was released"
                    finally:gate.set()
                    print("PASS disconnected request cancels network and recycles capacity",service,flush=True)
                    gate=hold(server);gates.append(gate)
                    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                        started=time.monotonic()
                        pending=pool.submit(b.req,port,path=path,token=token,service=service)
                        try:
                            assert server.arrived.wait(5)
                            health(port,service,token)
                            status,_=pending.result(timeout=19)
                            elapsed=time.monotonic()-started
                            assert status==502 and 12<elapsed<19,("upstream deadline",status,elapsed)
                        finally:gate.set()
                    print("PASS 15s upstream deadline without blocking health",service,flush=True)
                    gate=hold(server);gates.append(gate)
                    conn=disconnect(port,service,token,path)
                    try:
                        assert server.arrived.wait(5)
                        started=time.monotonic();proc.terminate();proc.wait(timeout=5)
                        assert proc.returncode==0 and time.monotonic()-started<5
                        assert not gate.is_set()
                    finally:gate.set();conn.close()
                    assert a.state()==before
                    print("PASS shutdown cancels and drains in-flight worker before DB release",service,flush=True)
                finally:
                    if proc.poll() is None:f.stop(instance)
                    else:log.close()
        finally:
            for gate in gates:gate.set()
            server.shutdown();server.server_close();worker.join(timeout=3)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
