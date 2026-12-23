"""Compare reusable C provider resolver with actual Rust subtitle test route.
Loopback mock only; C harness never makes network requests or outputs credentials.
"""
import copy,json,pathlib,subprocess,tempfile,threading,socket,time
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f
import bilibili_settings_differential as b
from bilibili_type_core_differential import setting

CORE=f.C.parent/"vr_model_provider_core_test"

class Mock(BaseHTTPRequestHandler):
    def do_POST(self):
        payload=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append((self.path,self.headers.get("Authorization")=="Bearer synthetic-model-key",
                                    self.headers.get("Authorization") is not None,payload))
        raw=b'{"choices":[{"message":{"content":"{\\"translation\\":\\"translated\\"}"}}],"usage":{"prompt_tokens":2,"completion_tokens":1}}'
        self.send_response(200);self.send_header("Content-Type","application/json");self.send_header("Content-Length",str(len(raw)));self.end_headers();self.wfile.write(raw)
    def log_message(self,*args):pass

def start(root,db,service):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",INTERNAL_API_SECRET=b.SECRET)
    log=(root/("service.log" if service else "api.log")).open("wb")
    args=[str(f.RUST),"service","subtitle-service"] if service else [str(f.RUST),"api"]
    proc=subprocess.Popen(args,env=env,stdout=log,stderr=log)
    for _ in range(160):
        if proc.poll() is not None:
            log.close();raise RuntimeError("Rust instance startup failed")
        try:
            if urlopen(f"http://127.0.0.1:{port}/health",timeout=1).status==200:return proc,log,port
        except OSError:pass
        time.sleep(.1)
    f.stop((proc,log,port));raise RuntimeError("startup timeout")

def request(port,service):
    url=f"http://127.0.0.1:{port}"+("" if service else "/api/v1")+"/subtitle/translate/test"
    key="x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"
    r=Request(url,method="POST",headers={key:b.HMAC if service else f.TOKEN,"content-type":"application/json"},data=b'{"text":"sample"}')
    try:res=urlopen(r,timeout=20)
    except HTTPError as err:res=err
    with res:return res.status,json.load(res)

def core(profile,catalog,p="",m=""):
    return json.loads(subprocess.check_output([str(CORE)],input=json.dumps({"profile":profile,"catalog":catalog,"provider_id":p,"model_id":m}),text=True))

def main():
    db=f.initialize()
    mock=ThreadingHTTPServer(("127.0.0.1",0),Mock);mock.requests=[]
    thread=threading.Thread(target=mock.serve_forever,daemon=True);thread.start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}"
    profile={"translate_provider":"openai","translate_model_provider_id":" p ","translate_model_id":" m "}
    entry={"id":"p","api_key_enc":"dbplain:v1:synthetic-model-key","base_url":origin+"/v1",
           "models":[{"id":"m"}]}
    cases=[
      ({},{},{}),
      ({},{"base_url":origin+"/"}, {"temperature":9,"max_output_tokens":"+4096","context_window":"65536","enable_thinking":True,"agent_stream":False,"fast_mode":True}),
      ({},{"base_url":origin+"/custom///"},{"temperature":-3}),
      ({},{"base_url":origin+"/custom/chat/completions?q=ok"},{"openai_reasoning_effort":"xhigh","fast_mode":True,"enable_thinking":True,"max_output_tokens":20000}),
      ({},{"api_type":"cerebras"},{"temperature":0.6,"fast_mode":True,"openai_reasoning_effort":"high","max_output_tokens":300}),
      ({},{"api_key_enc":"  ","timeout_seconds":0,"max_retries":0},{"temperature":"1","max_output_tokens":"invalid","context_window":0}),
      ({},{"api_key_enc":"synthetic-model-key","timeout_seconds":9999,"max_retries":99},{"context_window":9007199254740992,"max_output_tokens":9007199254740992}),
      ({},{"api_key_enc":None},{"temperature":1,"enable_thinking":"true","fast_mode":"true","openai_reasoning_effort":None}),
      ({"translate_model_provider_id":"legacy"},{},{}),
      ({"translate_model_provider_id":"other"},{},{}),
      ({"translate_model_id":"other"},{},{}),
      ({"translate_model_provider_id":"index_translate"},{},{}),
      ({},{"api_type":"unsupported"},{}),
      ({},{"base_url":None},{}),
      ({},{"base_url":"invalid"},{}),
      ({},{"base_url":"http://10.0.0.1/v1"},{}),
      ({},{"base_url":"file:///tmp/test"},{}),
      ({},{"base_url":origin.replace("://","://user:pass@")},{}),
      ({},{"api_key_enc":"dbplain:v1:abc\ndef"},{}),
      ({},{"api_key_enc":"dbplain:v1:"+"x"*16385},{}),
      ({},{},{"context_window":"300","max_output_tokens":300}),
      ({},{},{"context_window":300,"max_output_tokens":"301"}),
    ]
    with tempfile.TemporaryDirectory(prefix="vr-model-provider-") as tmp:
      root=pathlib.Path(tmp);instances=[]
      try:
        for service in (False,True):instances.append(start(root,db,service))
        for service,instance in zip((False,True),instances):
          for i,(prof,attrs,model) in enumerate(cases):
            p=dict(profile,**prof);e=copy.deepcopy(entry);e.update(attrs);e["models"][0].update(model);catalog={"providers":[e]}
            setting("subtitle.auto_profile",p);setting("subtitle.model_providers",catalog)
            mock.requests.clear()
            status,body=request(instance[2],service)
            result=core(p,catalog,p["translate_model_provider_id"],p["translate_model_id"])
            assert status==result["status"],("status",service,i,status,result["status"],body)
            if status==200:
                assert body=={"translated_text":"translated"}
                assert len(mock.requests)==1
                path,key_match,key_set,actual=mock.requests[0]
                assert result["endpoint"]==origin+path
                assert result["key_matches_synthetic"]==key_match and result["key_set"]==key_set
                actual.pop("messages");actual.pop("response_format")
                assert actual==result["body"],("body",service,i,actual,result["body"])
            else:
                prefix={400:"invalid input: ",404:"resource not found: "}[status]
                assert body["detail"]==prefix+result["error"],("error",service,i,body,result)
                assert not mock.requests
          print("PASS actual Rust provider resolution, error order, token headers and request options",service,flush=True)
        c={"providers":[entry,dict(entry,id="other",models=[{"id":"x"}])]}
        for provider,model,expected in [("","","p"),("legacy","retired","p"),("p","","p"),(" other "," x ","other")]:
            assert core(profile,c,provider,model)["id"]==expected
        assert core(profile,c,"other","")["status"]==400
        assert core(profile,{"providers":[entry]*201})["status"]==400
        print("PASS explicit/inherited selection and catalog cap")
      finally:
        for instance in reversed(instances):f.stop(instance)
        mock.shutdown();mock.server_close()
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
