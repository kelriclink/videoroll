"""Read-only Bilibili metadata parity, exclusively local mock and isolated PG18."""
import json,pathlib,subprocess,tempfile,threading
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import bilibili_settings_differential as b
import bilibili_auth_differential as a
import source_recovery_differential as f

ME="/bilibili/auth/me"
TYPES="/bilibili/archive/types"
class Mock(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.observed.append((self.path,self.headers.get("Cookie"),self.headers.get("User-Agent")))
        if self.server.mode=="redirect":
            self.send_response(302);self.send_header("Location","/should-not-follow");self.send_header("Content-Length","0");self.end_headers();return
        if self.server.mode=="large-header":
            self.send_response(200);self.send_header("Content-Length",str(2*1024*1024+1));self.end_headers();return
        if self.server.mode=="large-stream":
            self.send_response(200);self.end_headers()
            try:self.wfile.write(b"x"*(2*1024*1024+1))
            except (BrokenPipeError,ConnectionResetError):pass
            return
        body=self.server.body
        self.send_response(503 if self.server.mode=="error" else 200)
        self.send_header("Content-Length",str(len(body)));self.end_headers();self.wfile.write(body)
    def log_message(self,*args):pass

def main():
    db=f.initialize()
    server=ThreadingHTTPServer(("127.0.0.1",0),Mock)
    server.observed=[];server.mode="normal";server.body=b"{}"
    worker=threading.Thread(target=server.serve_forever,daemon=True);worker.start()
    with tempfile.TemporaryDirectory(prefix="vr-bili-read-") as tmp:
        root=pathlib.Path(tmp);instances=[]
        mock=f"http://127.0.0.1:{server.server_address[1]}"
        env={"VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK":"true","VIDEOROLL_V2_TEST_BILIBILI_BASE":mock,
             "HTTP_PROXY":"http://127.0.0.1:1","HTTPS_PROXY":"http://127.0.0.1:1","ALL_PROXY":"http://127.0.0.1:1"}
        try:
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service,env))
            normal={"cookie_enc":"dbplain:v1:SESSDATA=synthetic-sess; bili_jct=synthetic-jct"}
            expected="SESSDATA=synthetic-sess; bili_jct=synthetic-jct"
            tree={"id":17,"name":"科技","extra":{"enabled":True},"children":[{"id":180,"name":"知识","visible":True}]}
            levels={"id":9,"name":"leaf"}
            for i in range(8):levels={"id":i,"name":"level","children":[levels]}
            deep={"id":0,"name":"too-deep","children":[levels]}
            cases=[
                (ME,None,"normal",{},400,None),
                (TYPES,None,"normal",{},400,None),
                (ME,normal,"normal",{"code":0,"data":{"mid":117,"uname":"  科学人  ","userid":"creator","sign":"","rank":100}},200,expected),
                (ME,normal,"normal",{"code":0,"data":{"mid":"+117","uname":"creator","userid":0,"rank":"0","sign":False}},200,expected),
                (ME,{"sessdata_enc":"dbplain:v1:synthetic-sess","bili_jct_enc":"synthetic-jct"},"normal",{"code":0,"data":{"mid":117,"uname":"creator"}},200,expected),
                (ME,{"cookie_enc":"dbplain:v1:Cookie: "+expected},"normal",{"code":0,"data":{"mid":117,"uname":"creator"}},200,expected),
                (ME,normal,"normal",{"code":-101},401,expected),
                (ME,normal,"normal",{"code":0,"data":{"mid":" 117","uname":"creator"}},502,expected),
                (ME,normal,"normal",{"code":0,"data":{"mid":117,"uname":"  "}},502,expected),
                (ME,normal,"normal",{"code":0,"data":[]},502,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":[tree]}},200,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":[levels]}},200,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":[deep]}},502,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":[{"id":"17","name":"x"}]}},502,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":[{"id":1,"name":"x","children":None}]}},502,expected),
                (TYPES,normal,"normal",{"code":0,"data":{"typelist":"bad"}},200,expected),
                (TYPES,normal,"normal",{"code":-1},502,expected),
                (TYPES,normal,"normal",b'{"code":-1,"code":0,"data":{"typelist":[{"id":1,"id":2,"name":"a","name":"b"}]}}',200,expected),
                (ME,normal,"normal",b"invalid JSON synthetic-sess",502,expected),
                (ME,normal,"error",{},502,expected),
                (TYPES,normal,"redirect",{},502,expected),
                (TYPES,normal,"large-header",{},502,expected),
                (TYPES,normal,"large-stream",{},502,expected),
                (ME,{"cookie_enc":"dbplain:v1:bad\nvalue"},"normal",{},400,None)]
            for service in (False,True):
                ports=[p[2] for p in instances[(2 if service else 0):(4 if service else 2)]]
                token=b.HMAC if service else f.TOKEN
                for i,(path,stored,mode,payload,status,cookie) in enumerate(cases):
                    a.seed(stored);before=a.state();server.mode=mode;server.body=payload if isinstance(payload,bytes) else json.dumps(payload).encode()
                    response=[]
                    for port in ports:
                        server.observed.clear()
                        result=b.req(port,path=path,token=token,service=service)
                        assert result[0]==status,("status",service,i,result[0],status)
                        assert "synthetic-sess" not in json.dumps(result) and "synthetic-jct" not in json.dumps(result)
                        assert a.state()==before,("state modified",service,i)
                        if cookie is None:assert not server.observed,("unexpected request",service,i)
                        else:
                            assert len(server.observed)==1,("redirect/retry",service,i)
                            p,c,u=server.observed[0]
                            assert c==cookie and u=="videoroll/0.1",("headers",service,i)
                            assert p=="/x/member/web/account" if path==ME else p.startswith("/x/vupre/web/archive/pre?ts=") and p.rsplit("=",1)[1].isdigit(),("path",service,i)
                        response.append(result)
                    assert response[0]==response[1],("DTO mismatch",service,i,response[0][0])
                a.seed(normal);server.observed.clear()
                for bad in (None,"bad"):
                    x,y=[b.req(p,path=ME,token=bad,service=service) for p in ports]
                    assert x[0]==y[0] and x[0] in (401,403)
                assert not server.observed
                print("PASS Bilibili metadata bounded mock, credential fallback, DTO, errors and auth",service,flush=True)
            invalid=dict(env,VIDEOROLL_V2_TEST_BILIBILI_BASE=mock+"/not-root")
            a.seed(normal);server.observed.clear()
            for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,False,invalid))
            x,y=[b.req(p[2],path=ME,token=f.TOKEN) for p in instances[-2:]]
            assert x==y and x[0]==400 and not server.observed
            print("PASS Bilibili metadata invalid test-origin guard",flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
            server.shutdown();server.server_close();worker.join(timeout=3)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
