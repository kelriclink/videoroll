"""Compare pure C recommendation core to actual Rust route with local model/Bili mocks.

C HTTP route remains unavailable until provider resolution, async network and
AI usage accounting have been migrated. This tests the deterministic core only.
"""
import json,pathlib,subprocess,tempfile,threading,uuid
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import bilibili_settings_differential as b
import bilibili_auth_differential as a
import source_recovery_differential as f

ROUTE="/bilibili/archive/type/recommend"
CORE=f.C.parent/"vr_bilibili_type_core_test"
class Mock(BaseHTTPRequestHandler):
    def do_GET(self):
        assert self.path.startswith("/x/vupre/web/archive/pre?ts=")
        assert self.headers.get("Cookie")=="SESSDATA=synthetic-type"
        raw=self.server.partition.encode()
        self.send_response(200);self.send_header("Content-Length",str(len(raw)));self.end_headers();self.wfile.write(raw)
    def do_POST(self):
        assert self.path=="/v1/chat/completions" and self.headers.get("Authorization")=="Bearer synthetic-model-key"
        size=int(self.headers["Content-Length"]);assert 0<size<8*1024*1024
        self.server.requests.append(json.loads(self.rfile.read(size)))
        if self.server.mode=="unavailable":
            self.send_response(503);self.send_header("Content-Length","0");self.end_headers();return
        value={"choices":[{"message":{"content":self.server.content}}],
               "usage":{"prompt_tokens":10,"completion_tokens":5}}
        raw=json.dumps(value,ensure_ascii=False).encode()
        self.send_response(200);self.send_header("Content-Type","application/json");self.send_header("Content-Length",str(len(raw)));self.end_headers();self.wfile.write(raw)
    def log_message(self,*args):pass

def setting(key,value):
    f.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES({f.literal(key)},{f.literal(json.dumps(value,ensure_ascii=False))}::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")

def request(port,service,token,payload):
    from urllib.request import Request,urlopen
    from urllib.error import HTTPError
    key="x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"
    r=Request(f"http://127.0.0.1:{port}"+("" if service else "/api/v1")+ROUTE,
              method="POST",headers={key:token,"content-type":"application/json"},data=json.dumps(payload).encode())
    try:res=urlopen(r,timeout=20)
    except HTTPError as e:res=e
    with res:return res.status,json.load(res)

def main():
    db=f.initialize()
    mock=ThreadingHTTPServer(("127.0.0.1",0),Mock)
    mock.requests=[];mock.partition="{}";mock.mode="";mock.content=None
    worker=threading.Thread(target=mock.serve_forever,daemon=True);worker.start()
    with tempfile.TemporaryDirectory(prefix="vr-bili-type-core-") as tmp:
        root=pathlib.Path(tmp);instances=[]
        origin=f"http://127.0.0.1:{mock.server_address[1]}"
        env={"VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK":"true","VIDEOROLL_V2_TEST_BILIBILI_BASE":origin}
        task=str(uuid.uuid4())
        f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','youtube','authorized','created','rust')")
        a.seed({"cookie_enc":"dbplain:v1:SESSDATA=synthetic-type"})
        setting("subtitle.auto_profile",{"translate_provider":"openai","translate_model_provider_id":"fixture","translate_model_id":"synthetic-model"})
        def tree(nodes):return {"code":0,"data":{"typelist":nodes}}
        base=tree([{"id":17,"name":" 科技 ","children":[{"id":180,"name":" 知识 "},{"id":181,"name":"编程"}]},
                   {"id":180,"name":"重复"},{"id":0,"name":"invalid"},{"id":9,"name":""},None])
        default={"api_type":"openai","fast_mode":False,"reasoning_effort":"default","max_output_tokens":None}
        # Each case: partition, summary or None, requested text, resolved model override,
        # mock assistant content, mode. Model resolution is intentionally via Rust only.
        levels={"id":999,"name":"too-deep"}
        for i in range(13):levels={"name":"depth","children":[levels]}
        cases=[
          (base,None,"  测试电子电路  ",{},'{"typeid":"180","reason":"  电路科技  "}',"normal"),
          (base,None,"hallucinated",{},'{"typeid":98765,"reason":"invented"}',"normal"),
          (base,None,"invalid json",{},"not a JSON value","normal"),
          (base,None,"unavailable",{},None,"unavailable"),
          (base,None,"missing content",{},None,"normal"),
          (base,None,"😀"*2005,{"fast_mode":True,"reasoning_effort":"medium","max_output_tokens":2048},'{"typeid":181,"reason":"code"}',"normal"),
          (base,None,"cerebras",{"api_type":"cerebras","fast_mode":True,"reasoning_effort":"high","max_output_tokens":300},'{"typeid":181}',"normal"),
          (tree([{"name":" ","children":[{"id":"5","name":" /子 "}]},{"id":6,"name":"技术","children":{"not":"array"}}]),
           None,"fallback choices",{},'{"typeid":"+5","reason":"path"}',"normal"),
          (tree([levels,{"id":23,"name":"valid"}]),None,"depth",{},'{"typeid":999}',"normal"),
          (tree([{"id":i,"name":f"n{i}"} for i in range(1,1002)]),None,"count",{},'{"typeid":1001}',"normal"),
          (tree([{"id":100,"name":"😀"*120,"children":[{"id":101,"name":"  叶节点  "}]}]),None,"unicode name",{},'{"typeid":101}',"normal"),
          (base,"  摘要  ","ignored request",{},'{"typeid":180}',"normal"),
          (base,"   ","fallback",{},'{"typeid":180}',"normal"),
          (base," \t ","should not be used",{},'{"typeid":180}',"normal"),
          (base,None,"   ",{},'{"typeid":180}',"normal"),
          ({"code":-1},None,"upstream rejected",{},'{"typeid":180}',"normal"),
          ({"code":0,"data":{}},None,"missing candidates",{},'{"typeid":180}',"normal"),
          (tree([{"id":0,"name":"invalid"},{"id":1,"name":""}]),None,"empty candidates",{},'{"typeid":180}',"normal"),
          ('{"code":-1,"code":0,"data":{"typelist":[{"id":1,"id":8,"name":"old","name":"new"}]}}',None,"last dup",{},
           '{"typeid":1,"typeid":8,"reason":"last"}',"normal"),
          (base,None,"wrong reason type",{},'{"typeid":180,"reason":10}',"normal")]
        try:
            for service in (False,True):instances.append(b.start(f.RUST,root,db,service,env))
            for service,instance in zip((False,True),instances):
                token=b.HMAC if service else f.TOKEN
                for i,(partition,summary,raw_text,override,content,mode) in enumerate(cases):
                    model={"model":"synthetic-model",**default,**override}
                    catalog_model={"id":"synthetic-model","fast_mode":model["fast_mode"],"openai_reasoning_effort":model["reasoning_effort"]}
                    if model["max_output_tokens"] is not None:catalog_model["max_output_tokens"]=model["max_output_tokens"]
                    setting("subtitle.model_providers",{"providers":[{"id":"fixture","base_url":origin+"/v1","api_type":model["api_type"],
                        "api_key_enc":"dbplain:v1:synthetic-model-key","models":[catalog_model]}]})
                    if summary is None:f.sql(f"DELETE FROM app_settings WHERE key='bilibili.tags.{task}'")
                    else:setting(f"bilibili.tags.{task}",{"summary":summary})
                    payload={"task_id":task,"text":raw_text}
                    mock.partition=partition if isinstance(partition,str) else json.dumps(partition,ensure_ascii=False)
                    mock.requests.clear();mock.content=content;mock.mode=mode
                    rust_status,rust_body=request(instance[2],service,token,payload)
                    proc=subprocess.run([str(CORE)],input=json.dumps({"partition":mock.partition,"summary":summary,"text":raw_text,
                        "model":model,"available":mode!="unavailable","content":content}),text=True,capture_output=True,check=True)
                    c=json.loads(proc.stdout)
                    assert c["status"]==rust_status,("status",service,i,c["status"],rust_status)
                    if rust_status==200:
                        assert len(mock.requests)==1 and mock.requests[0]==c["request"],("prompt/options mismatch",service,i)
                        assert rust_body==c["response"],("result mismatch",service,i)
                    else:assert not mock.requests,("model called on invalid input",service,i)
                print("PASS Bili category pure C candidate/prompt/options/result vs actual Rust/model mock",service,flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
            mock.shutdown();mock.server_close();worker.join(timeout=3)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
