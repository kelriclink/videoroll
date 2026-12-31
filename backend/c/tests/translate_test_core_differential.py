"""Actual Rust diagnostic route vs dormant C request/response core and single
numeric-loopback OpenAI mock transport. C production route stays 501.
No external provider, real credential or C usage DB writer invoked."""
import copy,json,subprocess,tempfile,pathlib,threading,os
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from urllib.error import HTTPError
from urllib.request import Request,urlopen
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from bilibili_type_core_differential import setting

P="/subtitle/translate/test"
CORE=f.C.parent/"vr_translate_test_core_test"
class Mock(BaseHTTPRequestHandler):
    def do_POST(self):
        payload=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.calls.append(dict(path=self.path,payload=payload,has_token=self.headers.get("Authorization") is not None,
            token_ok=self.headers.get("Authorization")=="Bearer synthetic-model-key",index_ua=self.headers.get("User-Agent")=="Index-Translate-Client/1.0"))
        status,ctype,raw=self.server.reply
        self.send_response(status);self.send_header("Content-Type",ctype);self.send_header("Content-Length",str(len(raw)));self.end_headers()
        try:self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
    def log_message(self,*args):pass
def raw_request(port,prefix,headers,body):
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{prefix+P}",method="POST",data=body.encode(),
                         headers=dict(headers,**{"Content-Type":"application/json"})),timeout=12)
    except HTTPError as err:r=err
    with r:
        b=r.read()
        try:b=json.loads(b)
        except ValueError:b=b.decode(errors="replace")
        return r.status,b
def core(case):
    return json.loads(subprocess.check_output([str(CORE)],input=json.dumps([case],ensure_ascii=False),text=True,timeout=15))[0]
def envelope(content):
    return {"choices":[{"message":{"content":content}}],"usage":{"prompt_tokens":2,"completion_tokens":1}}
def main():
    mock=ThreadingHTTPServer(("127.0.0.1",0),Mock);mock.calls=[]
    threading.Thread(target=mock.serve_forever,daemon=True).start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}";index=origin+"/index"
    original_env=f.env_for
    f.env_for=lambda root,db:dict(original_env(root,db),VIDEOROLL_V2_INDEX_ENDPOINT=index)
    instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-translate-test-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (f.RUST,f.C):instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
            profile={"translate_provider":"openai","translate_model_provider_id":"fixture","translate_model_id":"m"}
            catalog={"providers":[{"id":"fixture","base_url":origin+"/v1","api_key_enc":"dbplain:v1:synthetic-model-key",
                                   "models":[{"id":"m"}]}]}
            cases=[]
            def case(body=None,prof=None,config=None,attrs=None,model=None,content='{"translation":" 译文 "}',http=200,envelope_override=None,sse=False):
                c=copy.deepcopy(catalog)
                if attrs:c["providers"][0].update(attrs)
                if model:c["providers"][0]["models"][0].update(model)
                raw=body if isinstance(body,str) else json.dumps(body if body is not None else {},ensure_ascii=False)
                env=envelope(content) if envelope_override is None else envelope_override
                if sse:
                    msg={"choices":[{"delta":{"content":content},"finish_reason":"stop"}],"usage":{"total_tokens":3}}
                    response=("data: "+json.dumps(msg,ensure_ascii=False)+"\n\ndata: [DONE]\n\n").encode()
                else:response=json.dumps(env,ensure_ascii=False).encode() if http==200 else b'{"error":"synthetic"}'
                cases.append((dict(body=raw,profile=dict(profile,**(prof or {})),settings=config or {},catalog=c,index_endpoint=index),env,http,"text/event-stream" if sse else "application/json",response))
            for body in [{},{"text":"  中文😀\0 text　","target_lang":"　zh　","style":"　口语自然　","ignored":3},
                         {"text":"x","target_lang":"","style":" "},{"text":"x","style":"高强度玩梗"},{"text":"x"*2000},{"text":"字"*2000},
                         {"text":""},{"text":"　 "},{"text":"x"*2001},{"text":"字"*2001},{"text":"x","target_lang":"字"*27},
                         {"text":"x","target_lang":"en\u0001"},{"text":"x","style":"s\u007f"},{"text":"x","style":"字"*67},
                         {"text":None},{"text":1},{"style":False},False,[],["x"],["x","fr","technical"],["x","fr","s","extra"],
                         [1,"fr","s","extra"],'{"text":"a","text":"b"}','{"text":"x","unknown":1,"unknown":2}',"null","{"]:
                case(body)
            for model in [{"enable_thinking":True,"max_output_tokens":99999},{"fast_mode":True,"openai_reasoning_effort":"xhigh","enable_thinking":True,"max_output_tokens":1024},
                          {"temperature":9},{"temperature":None},{"max_output_tokens":16}]:
                case({"text":"circuit","style":"高强度玩梗"},model=model)
            case({"text":"one"},attrs={"api_type":"cerebras"},model={"enable_thinking":True,"openai_reasoning_effort":"high","fast_mode":True,"max_output_tokens":200})
            for prof,attrs,mod in [({"translate_model_provider_id":"missing"},{},{}),({"translate_model_id":"missing"},{},{}),({"translate_provider":"noop"},{},{}),
                                    ({"translate_provider":""},{},{}),({},{"base_url":"http://example.invalid/v1"},{}),({},{"api_key_enc":"gAAAAinvalid"},{}),
                                    ({},{},{"context_window":10,"max_output_tokens":10})]:
                case(prof=prof,attrs=attrs,model=mod)
            for content in ['{"translation":" 结果 "}','{}','{"translation":" "}','{"translation":42}','null','[]',
                            '{"translation":"first","translation":"last"}','not JSON'," ",None,'{"translation":"x\u0000y"}']:
                case({"text":"source fallback"},content=content)
            case(http=503);case(envelope_override={"choices":[]});case(content='{"translation":"SSE result"}',sse=True)
            for settings in [{},{"index_max_tokens":16384,"index_temperature":9,"index_timeout_seconds":1000},
                             {"index_max_tokens":1,"index_temperature":-1,"index_timeout_seconds":1}]:
                case({"text":"　板子　","target_lang":"ja","style":"高强度玩梗"},prof={"translate_provider":"index_translate"},config=settings,content="  Index译文　")
            case({"text":"plain"},prof={"translate_provider":""},config={"default_provider":"index_translate"},content="index")
            depth_cases=[]
            for depth in (126,127,128,129,200):
                nested="["*depth+"0"+"]"*depth
                case('{"text":"sample","ignored":'+nested+'}')
                depth_cases.append(cases[-1])
                case('{"text":'+nested+'}')
                depth_cases.append(cases[-1])
                case({"text":"source fallback"},content='{"unrelated":'+nested+'}')
                depth_cases.append(cases[-1])
                case({"text":"fallback array"},content=nested)
                depth_cases.append(cases[-1])
                objects='{"x":'*depth+'0'+'}'*depth
                case({"text":"fallback object"},content=objects)
                depth_cases.append(cases[-1])
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                fast_mode=os.environ.get("VIDEOROLL_TRANSLATE_TEST_FAST")
                selected=depth_cases if fast_mode=="depth" else cases[38:57] if fast_mode=="response" else cases[18:24] if fast_mode=="1" else cases
                for i,(spec,env,http,ctype,reply) in enumerate(selected):
                    setting("subtitle.auto_profile",spec["profile"]);setting("subtitle.translate",spec["settings"]);setting("subtitle.model_providers",spec["catalog"])
                    mock.reply=(http,ctype,reply);mock.calls.clear()
                    a=raw_request(instances[ri][2],prefix,headers,spec["body"])
                    calls=list(mock.calls);mock.calls.clear()
                    mode=spec["profile"].get("translate_provider") or spec["settings"].get("default_provider","openai")
                    is_index=mode=="index_translate"
                    # Only the reviewed numeric-loopback transport gets a
                    # C test call; Index body/UA/response stay plan-only.
                    opt=dict(spec,run=bool(calls) and not is_index)
                    if is_index and calls:opt["envelope"]=env
                    b=core(opt)
                    if fast_mode=="depth":print("DEPTH",prefix,i,a[0],b["status"],flush=True)
                    assert a[0]==b["status"],(i,a,b["status"],b.get("error"),spec["body"][:80])
                    if a[0]==200:assert a[1]==b["response"],(i,a,b.get("response"))
                    if calls:
                        assert len(calls)==1
                        expected=calls[0]["payload"]
                        if is_index and spec["settings"].get("index_max_tokens")==16384:
                            # Legacy Rust caps this valid setting at 8192. C now honors
                            # the full settings range; all other fields must still match.
                            assert expected["max_tokens"]==8192
                            expected=dict(expected,max_tokens=16384)
                        assert expected==b["payload"],(i,"payload mismatch")
                        assert calls[0]["has_token"]==b["has_token"]
                        if is_index:
                            assert calls[0]["path"]=="/index" and calls[0]["index_ua"] and b["user_agent"]=="Index-Translate-Client/1.0" and not mock.calls
                        else:
                            assert len(mock.calls)==1 and mock.calls[0]["payload"]==calls[0]["payload"] and mock.calls[0]["path"]==calls[0]["path"]
                            assert mock.calls[0]["token_ok"]==calls[0]["token_ok"]
                    else:assert not mock.calls
                print("PASS",len(selected),"actual Rust diagnostic cases vs dormant C, exact payload/DTO and single loopback attempt",prefix,flush=True)
                # No C HTTP route ever executes the synthetic model.
                setting("subtitle.auto_profile",profile);setting("subtitle.model_providers",catalog);mock.calls.clear()
                result=raw_request(instances[ci][2],prefix,headers,'{"text":"sample"}')
                assert result[0]==501 and not mock.calls,result
            print("PASS default C HTTP501 (both entries); Index plan-only; no live provider")
    finally:
        for inst in reversed(instances):f.stop(inst)
        mock.shutdown();mock.server_close()
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
