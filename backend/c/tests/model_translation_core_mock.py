"""Loopback recreation of original Rust thinking_real_postgres_http fixture.
No Rust worker starts; prior transport/usage tests exercise actual Rust routes.
This state-machine test checks source-defined behavior with the same mock sequence.
"""
import json,subprocess,secrets,threading,os,time
from http.server import BaseHTTPRequestHandler
import source_recovery_differential as f
from bilibili_type_core_differential import setting
from model_client_core_differential import QuietServer,event,delta

CORE=f.C.parent/"vr_model_translation_core_test"
REJECT=(400,"application/json",b'{"error":{"message":"unknown enable_thinking"}}')
CONTEXT=(400,"application/json",b'{"error":{"code":"context_length_exceeded"}}')
SSE=(200,"text/event-stream",event({"choices":[{"delta":{"reasoning_content":"private synthetic reasoning"}}]})+
     event(delta('{"items":[]}'))+event({"choices":[{"finish_reason":"stop"}],"usage":{"total_tokens":23}})+b"data: [DONE]\n")
JSON=(200,"application/json",b'{"choices":[{"message":{"content":"{\\"items\\":[]}"}}],"usage":{"total_tokens":10}}')

class Mock(BaseHTTPRequestHandler):
    def do_POST(self):
        value=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.calls.append((value,self.headers.get("Accept")=="text/event-stream",
                                  self.headers.get("Authorization")=="Bearer synthetic-model-key"))
        i=len(self.server.calls)-1
        status,ctype,raw=self.server.sequence[min(i,len(self.server.sequence)-1)]
        self.send_response(status);self.send_header("Content-Type",ctype);self.send_header("Content-Length",str(len(raw)));self.end_headers()
        try:self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
    def log_message(self,*args):pass

def count():return int(f.sql("SELECT count(*) FROM ai_usage_events"))
def rows():
    return json.loads(f.sql("""SELECT COALESCE(json_agg(json_build_object('success',success,'status',status_code,'tokens',total_tokens,'error',error_type) ORDER BY created_at),'[]') FROM ai_usage_events"""))

def main():
    db=f.initialize();guard=secrets.token_hex(16)
    setting("test.model_usage.guard",{"nonce":guard})
    mock=QuietServer(("127.0.0.1",0),Mock);mock.calls=[];mock.sequence=[]
    thread=threading.Thread(target=mock.serve_forever,daemon=True);thread.start()
    url=f"http://127.0.0.1:{mock.server_address[1]}/v1/chat/completions"
    env=dict(os.environ,VR_MODEL_USAGE_TEST_DSN=db,VR_MODEL_USAGE_TEST_GUARD=guard)
    def run(sequence,api="openai",thinking=True,fast=False,effort="default",mode="normal"):
        mock.calls.clear();mock.sequence=sequence
        cmd=[str(CORE),url,api,str(thinking).lower(),str(fast).lower(),effort,mode]
        result=json.loads(subprocess.check_output(cmd,env=env,text=True,timeout=15))
        return result,list(mock.calls)
    try:
        # Exact source sequence in Rust thinking_real_postgres_http.
        result,calls=run([REJECT,SSE])
        assert result=={"outcome":1,"status":200,"rejection":0,"attempts":2,"observed":2,"written":2,"content":'{"items":[]}'},result
        assert len(calls)==2 and all(accept and token for _,accept,token in calls)
        first,second=(c[0] for c in calls)
        assert first["stream"] and first["enable_thinking"] and first["chat_template_kwargs"]=={"enable_thinking":True}
        assert second["stream"] and "enable_thinking" not in second and "chat_template_kwargs" not in second
        assert second=={k:v for k,v in first.items() if k not in ("enable_thinking","chat_template_kwargs")}
        result,calls=run([JSON],api="cerebras")
        assert result["outcome"]==1 and result["observed"]==result["written"]==result["attempts"]==1
        assert calls[0][0]["reasoning_format"]=="parsed" and calls[0][0]["max_completion_tokens"]==100
        assert all(k not in calls[0][0] for k in ("response_format","enable_thinking","chat_template_kwargs","max_tokens"))
        assert calls[0][1:] == (True,True)
        result,calls=run([CONTEXT],api="cerebras")
        assert result["outcome"]==3 and result["rejection"]==1 and result["observed"]==result["written"]==1
        assert count()==4 and len(calls)==1
        assert rows()==[{"success":False,"status":400,"tokens":0,"error":"HttpError"},{"success":True,"status":200,"tokens":23,"error":None},
                        {"success":True,"status":200,"tokens":10,"error":None},{"success":False,"status":400,"tokens":0,"error":"HttpError"}]
        print("PASS original four-call fixture: explicit fallback, SSE/Cerebras, typed context rejection, exactly four SQL events",flush=True)
        for params,sequence,expected in [
            ({"api":"cerebras"},[REJECT,SSE],(3,2,1,1)),
            ({"thinking":False},[REJECT,SSE],(3,2,1,1)),
            ({},[CONTEXT,SSE],(3,1,1,1)),
            ({},[REJECT,REJECT,SSE],(3,2,2,2)),
            ({"mode":"cancel-fallback"},[REJECT,SSE],(7,0,1,1)),
            ({"mode":"cancel-first"},[SSE],(7,0,1,0)),
            ({},[(429,"application/json",b'{"error":"busy"}'),SSE],(3,0,1,1)),
        ]:
            before=count();result,calls=run(sequence,**params)
            assert tuple(result[k] for k in ("outcome","rejection","attempts","observed"))==expected,(params,result)
            assert result["written"]==expected[-1] and count()==before+expected[-1] and len(calls)==expected[-1]
        result,calls=run([SSE],fast=True,effort="high")
        body,accept,token=calls[0]
        assert accept and token and body["stream"] and body["service_tier"]=="priority" and body["reasoning_effort"]=="high" and body["max_completion_tokens"]==100
        assert all(k not in body for k in ("enable_thinking","chat_template_kwargs","temperature","max_tokens"))
        assert result["outcome"]==1
        # Failure of optional per-attempt telemetry never blocks fallback/final.
        f.sql("""CREATE FUNCTION test_reject_usage() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic failure'; END; $$;
                 CREATE TRIGGER test_reject_usage BEFORE INSERT ON ai_usage_events FOR EACH ROW EXECUTE FUNCTION test_reject_usage()""")
        before=count();result,calls=run([REJECT,SSE])
        assert result["outcome"]==1 and result["observed"]==result["attempts"]==2 and result["written"]==0 and count()==before
        assert len(calls)==2
        print("PASS no fallback guards, cancellation at boundary, repeated poll, provider options, fail-soft accounting",flush=True)
    finally:
        mock.shutdown();mock.server_close()
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
