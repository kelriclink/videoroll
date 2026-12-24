#!/usr/bin/env python3
"""Actual original Rust/C ASR test preflight; no eligible Rust calls."""
import json,pathlib,subprocess,tempfile,threading
from http.server import ThreadingHTTPServer
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_knowledge_validate_differential import Trap,HITS,snapshot,post,encode

P="/subtitle/asr/"
SECRET="synthetic-ASR-input-never-echo"
def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    threading.Thread(target=trap.serve_forever,daemon=True).start()
    origin=f"http://127.0.0.1:{trap.server_port}/v1"
    original=f.env_for
    f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_ALLOW_TEST_ASR_LOOPBACK="true",
        VIDEOROLL_V2_TEST_CLOUDFLARE_BASE=origin,VIDEOROLL_V2_TEST_GROQ_BASE=origin)
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-asr-preflight-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (f.RUST,f.C):instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
            before=snapshot()
            ext={"base_url":origin}
            cf={"account_id":"synthetic-12","model":"@cf/example/model"}
            invalid=[
                ("external",{}, "base_url is required"),("external",[], "base_url is required"),
                ("external",None,"base_url is required"),("external",1,"base_url is required"),
                ("external",{"base_url":None},"base_url must be a string"),
                ("external",{"base_url":""},"base_url length is out of range"),
                ("external",{"base_url":"字"*2049},"base_url length is out of range"),
                ("external",dict(ext,api_key=7,model=False),"api_key must be a string"),
                ("external",dict(ext,api_key=SECRET,model=False),"model must be a string"),
                ("external",dict(ext,api_key="字"*4097),"api_key length is out of range"),
                ("external",dict(ext,model="🧪"*257),"model length is out of range"),
                ("external",dict(ext,batch_size=0,vad_threshold=False),"batch_size out of range"),
                ("external",dict(ext,batch_size=1,vad_enabled=0),"vad_enabled must be boolean"),
                ("external",dict(ext,batch_size=None,vad_threshold=None,vad_enabled=None,condition_on_previous_text=0),"condition_on_previous_text must be boolean"),
                ("groq",{"api_key":None,"model":False},"api_key must be a string"),
                ("groq",{"api_key":"a"*4097},"api_key length is out of range"),
                ("groq",{"model":"🧪"*257},"model length is out of range"),
                ("cloudflare",{},"account_id is required"),
                ("cloudflare",{"account_id":""},"account_id length is out of range"),
                ("cloudflare",{"account_id":"x","model":None},"model must be a string"),
                ("cloudflare",{"account_id":"字"*129},"account_id length is out of range"),
                ("cloudflare",{"account_id":"x"},"model is required"),
                ("cloudflare",{"account_id":"x","model":""},"model length is out of range"),
                ("cloudflare",dict(cf,api_key=[]),"api_key must be a string"),
                ("cloudflare",dict(cf,model="字"*257),"model length is out of range"),
            ]
            for key,low,high in (("batch_size",1,32),("vad_threshold",.1,.95),
                        ("min_silence_ms",50,5000),("speech_pad_ms",0,2000),
                        ("max_segment_seconds",1,30),("max_segment_chars",10,500)):
                invalid.extend([("external",dict(ext,**{key:"2"}),key+" must be numeric"),
                                ("external",dict(ext,**{key:low-1}),key+" out of range"),
                                ("external",dict(ext,**{key:high+1}),key+" out of range")])
            invalid_raw=[
                ("external",b'{"base_url":"","base_url":null}',"base_url must be a string"),
                ("external",json.dumps(dict(ext,unknown=json.loads("["*125+"0"+"]"*125),model=False)).encode(),"model must be a string"),
            ]
            failures=[
                ("groq",{"model":"bad","api_key":SECRET},"Groq Whisper model must be whisper-large-v3 or whisper-large-v3-turbo"),
                ("groq",{"model":"　 ","api_key":SECRET},"Groq Whisper model must be whisper-large-v3 or whisper-large-v3-turbo"),
                ("groq",{"model":"whisper-large-v3\u0000","api_key":SECRET},"Groq Whisper model must be whisper-large-v3 or whisper-large-v3-turbo"),
                ("cloudflare",dict(cf,account_id="a!",model="bad",api_key=SECRET),"Cloudflare Workers AI account ID contains invalid characters"),
                ("cloudflare",dict(cf,account_id="a　b",api_key=SECRET),"Cloudflare Workers AI account ID contains invalid characters"),
                ("cloudflare",dict(cf,model="bad",api_key=SECRET),"Cloudflare Workers AI model must be a valid @cf/ model ID"),
                ("cloudflare",dict(cf,account_id="　abc-12　",model="@cf/model?x"),"Cloudflare Workers AI model must be a valid @cf/ model ID"),
            ]
            holds=[
                ("external",dict(ext,api_key=SECRET,batch_size=1,vad_enabled=True)),
                ("external",dict(ext,api_key=SECRET,vad_threshold=.1,vad_enabled=0)),
                ("external",dict(ext,batch_size=.9999999999999)),
                ("external",dict(ext,unknown=1.1e308)),
                ("external",dict(ext,api_key=SECRET,base_url="not resolved")),
                ("groq",{}),("groq",{"model":"　whisper-large-v3　","api_key":SECRET}),
                ("cloudflare",dict(cf,api_key=SECRET)),("cloudflare",dict(cf,account_id="　 ",api_key=SECRET)),
            ]
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                def pair(kind,raw,mime="application/json"):
                    route=prefix+P+kind+"/test"
                    a=post(instances[ri][2],route,headers,raw,mime)
                    b=post(instances[ci][2],route,headers,raw,mime)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    assert not HITS
                    return a,b
                for kind,raw,message in [(k,encode(body),m) for k,body,m in invalid]+invalid_raw:
                    a,b=pair(kind,raw)
                    assert a==b==(400,"application/json",{"detail":"invalid input: "+message}),(kind,raw[:90],a,b)
                for kind,body,error in failures:
                    a,b=pair(kind,encode(body))
                    for status,mime,payload in (a,b):
                        assert status==200 and mime=="application/json",(kind,a,b)
                        elapsed=payload.pop("elapsed_ms")
                        assert type(elapsed)==int and elapsed>=0,(elapsed,payload)
                        assert payload==dict(ok=False,status_code=None,text="",segments=0,error="invalid input: "+error),payload
                for kind in ("external","groq","cloudflare"):
                    for raw in (b"{",b'{"ignored":1e309}',b'{"ignored":"\xff"}',b'{"ignored":'+b"["*127+b"0"+b"]"*127+b"}",b'{}\x00'):
                        a,b=pair(kind,raw)
                        assert a[:2]==b[:2]==(400,"text/plain"),(kind,raw[:20],a,b)
                    a,b=pair(kind,b"{}","text/plain")
                    assert a[:2]==b[:2]==(415,"text/plain"),(a,b)
                    for idx in (ri,ci):
                        assert post(instances[idx][2],prefix+P+kind+"/test",{},b"{}")[0]==401
                for kind,body in holds:
                    result=post(instances[ci][2],prefix+P+kind+"/test",headers,encode(body))
                    assert result==(501,"application/json",{"detail":"ASR test provider execution is not migrated"}),(kind,result)
                assert not HITS and snapshot()==before
                print("PASS",prefix,len(invalid)+len(invalid_raw),"exact validation errors,",len(failures),
                      "constant no-network failure receipts,",len(holds),"C-only holds; syntax/depth/MIME/auth, zero trap/DB changes",flush=True)
            for kind in ("external","groq","cloudflare"):
                assert post(instances[3][2],P+kind+"/test",{"x-videoroll-internal-token":"bad"},b"{}")[0]==403
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        trap.shutdown();trap.server_close()
if __name__=="__main__":main()
