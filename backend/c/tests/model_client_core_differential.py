"""Actual Rust diagnostics vs isolated C loopback multi transport.
No real model calls, credentials, production DB or C network route.
"""
import json,pathlib,subprocess,tempfile,threading,time,socket
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import source_recovery_differential as f
from model_provider_core_differential import start,request
from bilibili_type_core_differential import setting

CORE=f.C.parent/"vr_model_client_core_test"
BUDGET=256*1024

def event(o):return b"data: "+json.dumps(o,ensure_ascii=False).encode()+b"\n\n"
def delta(text,finish=None):return {"choices":[{"delta":{"content":text},"finish_reason":finish}]}
MESSAGE='{"translation":"translated"}'
SUCCESS=json.dumps({"choices":[{"message":{"content":MESSAGE}}],"usage":{"prompt_tokens":3,"completion_tokens":2}}).encode()

class QuietServer(ThreadingHTTPServer):
    def handle_error(self,request,client_address):
        # Client intentionally aborts oversized/error responses and cancels.
        import sys
        if isinstance(sys.exc_info()[1],(BrokenPipeError,ConnectionResetError)):return
        super().handle_error(request,client_address)

class Mock(BaseHTTPRequestHandler):
    protocol_version="HTTP/1.1"
    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        self.server.requests.append((self.path,self.headers.get("Authorization")=="Bearer synthetic-model-key"))
        status,ctype,raw,mode,extra=self.server.response
        if self.path=="/slow":status,ctype,raw,mode,extra=(200,"application/json",SUCCESS,"slow",{})
        if self.path=="/fast":status,ctype,raw,mode,extra=(200,"application/json",SUCCESS,"normal",{})
        self.send_response(status);self.send_header("Content-Type",ctype)
        for key,val in extra.items():self.send_header(key,val)
        if mode=="chunk":
            self.send_header("Transfer-Encoding","chunked")
        elif mode=="declared":
            self.send_header("Content-Length",str(BUDGET+1))
        elif mode=="broken":
            self.send_header("Content-Length",str(len(raw)+20));self.send_header("Connection","close")
        else:self.send_header("Content-Length",str(len(raw)))
        self.end_headers()
        try:
            if mode=="slow":time.sleep(2)
            if mode=="chunk":
                for i in range(0,len(raw),8192):
                    block=raw[i:i+8192];self.wfile.write(("%x\r\n"%len(block)).encode()+block+b"\r\n");self.wfile.flush()
                self.wfile.write(b"0\r\n\r\n")
            else:self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
        if mode in ("declared","broken"):self.close_connection=True
    def log_message(self,*args):pass

def core(url,timeout=5000,cancel=False):
    args=[str(CORE),url,str(timeout)]+(["cancel"] if cancel else [])
    return json.loads(subprocess.check_output(args,text=True,timeout=15))

def current():
    raw=f.sql("""SELECT jsonb_build_object('success',success,'status',status_code,'error',error_type,
        'input',input_tokens,'output',output_tokens,'total',total_tokens) FROM ai_usage_events ORDER BY created_at DESC LIMIT 1""")
    return json.loads(raw)

def main():
    db=f.initialize();mock=QuietServer(("127.0.0.1",0),Mock);mock.requests=[]
    thread=threading.Thread(target=mock.serve_forever,daemon=True);thread.start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}";url=origin+"/v1/chat/completions"
    profile={"translate_provider":"openai","translate_model_provider_id":"fixture","translate_model_id":"m"}
    catalog={"providers":[{"id":"fixture","base_url":origin+"/v1","api_key_enc":"dbplain:v1:synthetic-model-key","models":[{"id":"m"}]}]}
    setting("subtitle.auto_profile",profile);setting("subtitle.model_providers",catalog)
    sse="text/event-stream; charset=utf-8";js="application/json"
    cases=[
        (200,js,SUCCESS,"normal",{},1,None,0),
        (200,sse,b": heartbeat\r\n"+event({"choices":[{"delta":{"reasoning_content":"private synthetic reasoning"}}]})+
          event(delta('{"translation":'))+event(delta('"translated"}',"stop"))+
          event({"usage":{"prompt_tokens":7,"completion_tokens":3,"total_tokens":12}})+b"data: [DONE]\n","chunk",{},1,None,0),
        (200,sse,event({"choices":[{"message":{"content":[{"text":'{"translation":'},'"translated"}']}}]})+b"data: [DONE]","normal",{},1,None,0),
        (200,sse,b"invalid comment\ndata: not-json\n"+event(delta(MESSAGE,"stop")),"normal",{},1,None,0),
        (200,sse,event(delta(MESSAGE,"stop"))+event({"usage":{"input_tokens":11,"output_tokens":4}}),"normal",{},1,None,0),
        (200,sse,event(delta(MESSAGE))+b"data: [DONE]\n"+event({"error":{"message":"ignored"}}),"normal",{},1,None,0),
        (200,sse,event(delta(MESSAGE)),"normal",{},6,"InvalidResponseJson",0),
        (200,sse,event(delta("   ","stop")),"normal",{},6,"InvalidResponseJson",0),
        (200,sse,event(delta(MESSAGE,"length"))+b"data: [DONE]\n","normal",{},6,"InvalidResponseJson",0),
        (200,sse,event(delta(MESSAGE,"content_filter")),"normal",{},6,"InvalidResponseJson",0),
        (200,sse,event(delta(MESSAGE,"tool_calls")),"normal",{},6,"InvalidResponseJson",0),
        (200,sse,event({"error":{"message":"private error"}})+b"data: [DONE]","normal",{},6,"InvalidResponseJson",0),
        (200,sse,event(delta(MESSAGE,"stop"))+b"\xff","normal",{},6,"InvalidResponseJson",0),
        (200,js,b"not-json","normal",{},6,"InvalidResponseJson",0),
        (200,js,b"x"*(BUDGET+1),"declared",{},4,"OversizedResponse",0),
        (200,sse,b"x"*(BUDGET+1),"chunk",{},4,"OversizedResponse",0),
        (200,js,SUCCESS,"broken",{},5,"ResponseReadError",0),
        (400,js,b'{"error":{"code":"context_length_exceeded"}}',"normal",{},3,"HttpError",1),
        (400,js,b'{"error":{"message":"Unknown enable_thinking"}}',"normal",{},3,"HttpError",2),
        (400,js,b'x'*(16384+1),"normal",{},3,"HttpError",0),
        (429,js,b'{"error":"private"}',"normal",{"Retry-After":"1.5"},3,"HttpError",0),
        (503,js,b"private","normal",{},3,"HttpError",0),
        (302,js,b"private","normal",{"Location":origin+"/redirected"},3,"HttpError",0),
        (200,js,b'{"choices":[],"choices":'+json.dumps([{"message":{"content":MESSAGE}}]).encode()+b',"usage":{"prompt_tokens":77,"prompt_tokens":3,"completion_tokens":2}}',"normal",{},1,None,0),
        (200,sse,event(delta(MESSAGE,"stop"))+b'data: {"usage":{"prompt_tokens":77,"prompt_tokens":3,"completion_tokens":2}}\n',"normal",{},1,None,0),
    ]
    with tempfile.TemporaryDirectory(prefix="vr-model-transport-") as tmp:
      root=pathlib.Path(tmp);instances=[]
      try:
        for service in (False,True):instances.append(start(root,db,service))
        for service,instance in zip((False,True),instances):
          for i,(status,ctype,raw,mode,headers,outcome,error,rejection) in enumerate(cases):
            mock.response=(status,ctype,raw,mode,headers);mock.requests.clear()
            http,body=request(instance[2],service)
            usage=current();result=core(url)
            assert result["outcome"]==outcome and result["status"]==status,("outcome",service,i,result,usage)
            assert usage["status"]==status and usage["error"]==error and usage["success"]==(outcome==1),("usage",service,i,result,usage)
            assert result["rejection"]==rejection
            assert mock.requests==[("/v1/chat/completions",True)]*2,("auth or redirect",service,i,mock.requests)
            if outcome==1:
                assert http==200 and body=={"translated_text":"translated"}
                assert result["content"]==MESSAGE
                u=result.get("usage") or {}
                count_in=u.get("prompt_tokens",u.get("input_tokens",0));count_out=u.get("completion_tokens",u.get("output_tokens",0))
                assert (usage["input"],usage["output"],usage["total"])==(count_in,count_out,u.get("total_tokens",count_in+count_out))
            else:
                assert http==502,("http status",service,i,http,body)
                # Rust intentionally sanitizes 502 public errors; typed 400
                # classifications are covered by original rejected_field unit.
                assert body=={"detail":"upstream temporarily unavailable"}
                if outcome==4 and mode=="declared":assert result["oversized_declared"]
                if outcome==4 and mode=="chunk":assert not result["oversized_declared"]
                if status==429:assert result["has_retry_after"] and result["retry_after"]==1.5
                assert "private" not in json.dumps(result)
          print("PASS Rust/C bounded JSON/SSE, HTTP error, truncation, usage and redirect contract",service,flush=True)
        mock.response=(200,js,SUCCESS,"slow",{})
        r=core(url,timeout=150,cancel=False);assert r["outcome"]==5 and r["elapsed_ms"]<1000,r
        r=core(url,timeout=5000,cancel=True);assert r["outcome"]==7 and r["elapsed_ms"]<1000,r
        for forbidden in ("https://api.example.invalid/v1","http://localhost:12345/v1","http://127.0.0.1.evil.invalid:1234/v1","http://127.0.0.1:1234@10.0.0.1/v1","file:///tmp/no"):
            assert core(forbidden)=={"rejected":True}
        with socket.socket() as s:
            s.bind(("127.0.0.1",0));closed=s.getsockname()[1]
        r=core(f"http://127.0.0.1:{closed}/v1",timeout=1000);assert r["outcome"]==2 and r["status"]==0,r
        parallel=json.loads(subprocess.check_output([str(CORE),origin+"/slow","5000",origin+"/fast"],text=True,timeout=10))
        assert parallel=={"parallel":True}
        print("PASS cancellation, deadline, failed connection, fixed loopback scope and same-thread concurrent requests")
      finally:
        for instance in reversed(instances):f.stop(instance)
        mock.shutdown();mock.server_close()
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
