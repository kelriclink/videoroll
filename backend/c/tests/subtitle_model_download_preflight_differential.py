#!/usr/bin/env python3
"""Actual original Rust/C model download admission; no enabled eligible Rust."""
import pathlib,subprocess,tempfile,threading
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_knowledge_validate_differential import snapshot,post,encode

P="/subtitle/models/download"
HITS=[]
class Trap(BaseHTTPRequestHandler):
    def do_GET(self):
        HITS.append("GET");self.send_response(503);self.end_headers()
    do_HEAD=do_GET
    do_POST=do_GET
    def log_message(self,*args):pass

def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    threading.Thread(target=trap.serve_forever,daemon=True).start()
    origin=f"http://127.0.0.1:{trap.server_port}"
    original=f.env_for
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-download-preflight-") as tmp:
            root=pathlib.Path(tmp);model_root=root/"must-not-exist"
            before=snapshot()
            typed=[b"null",b"1",b"true",b'""',b"{}",b"[]",b'["cuda-whisper"]',
                   b'["cuda-whisper","x",null]',b'{"model":null}',b'{"model":7}',
                   b'{"model":"x","engine":null}',b'{"model":"x","name":4}',
                   b'{"model":"x","revision":[]}',b'{"model":"x","force":null}',
                   b'{"model":"x","force":1}',b'{"model":"x","force":"true"}',
                   b'{"model":"x","model":"y"}',b'{"model":"x","name":null,"name":null}',
                   b'{"model":"x","model":1e309}',b'["cuda-whisper","x",null,null,"false"]']
            syntax=[b"",b"{",b'{"model":"\xff"}',b'{"model":"x"}\x00',b'1e309',
                    b'{"model":1e309}',b'{"model":"x","force":1e309}',
                    b'["cuda-whisper","x",null,null,false,null]',b'{"model":"x","ignored":01}']
            invalid=[
                ({"engine":" FASTER-WHISPER ","model":"", "name":"!"},"unsupported model download engine: faster-whisper"),
                ({"engine":"","model":""},"unsupported model download engine: "),
                ({"engine":"bad-model","model":"tiny"},"unsupported model download engine: bad-model"),
                ({"model":"　 ","name":"!"},"model is required"),
                ({"model":""},"model is required"),
                ({"model":"tiny","name":" "},"invalid model name"),
                ({"model":"tiny","name":"-a"},"invalid model name"),
                ({"model":"tiny","name":"a/b","revision":".."},"invalid model name"),
                ({"model":"tiny","name":"a"*65},"invalid model name"),
                ({"model":"tiny","name":"字"},"invalid model name"),
                ({"model":"/x","revision":".."},"invalid model name"),
                ({"model":"foo/bar\\baz"},"invalid model name"),
                ({"model":"a"*65},"invalid model name"),
                ({"engine":"embedding","model":"bge-m3","name":" "},"model is required"),
                ({"engine":"embedding","model":"bge-m3","name":"."},"invalid embedding model name"),
                ({"engine":"embedding","model":"bge-m3","name":".."},"invalid embedding model name"),
                ({"engine":" EMBEDDING ","model":"bge-m3","name":"字"},"invalid model name"),
                ({"engine":"Embedding","model":"bge-m3","name":"a/b"},"invalid model name"),
                ({"engine":"embedding","model":"bge-m3","name":"字/测试","revision":".."},"invalid model revision"),
                ({"engine":"embedding","model":"bge-m3","name":"."*97,"revision":"../x"},"invalid model revision"),
                ({"model":"a/b/c","name":"ok","revision":"."},"invalid model revision"),
                ({"model":"x","name":"a","revision":"字"*86},"invalid model revision"),
                ({"model":"x","name":"a","revision":"a"*257},"invalid model revision"),
                ({"model":"a/b/c","name":"ok"},"invalid HF model repository ID"),
                ({"model":"a/b/c/d","name":"ok","revision":"a\\b"},"invalid HF model repository ID"),
                ({"model":"a/b/c","name":"ok","revision":" "},"invalid HF model repository ID"),
                (["cuda-whisper","a/b/c","ok",None],"invalid HF model repository ID"),
                (["cuda-whisper","a/b/c","ok",None,True],"invalid HF model repository ID"),
            ]
            for rev in ("/main","main/","a//b","a/..","a/.","a\n","\u0000"):
                invalid.append(({"model":"x","revision":rev},"invalid model revision"))
            for repo in ("/a","a/","a//b","a/..","a/.","a\\b","a\nb","a\u0000b",
                         "a"*4097,"/".join(["a"]*51)):
                invalid.append(({"model":repo,"name":"ok"},"invalid Hugging Face repository or file path"))
            for engine,models in (("openvino",["tiny","base","small","medium","large-v3"]),
                                  ("cuda-whisper",["large-v3","large-v3-turbo"]),
                                  ("embedding",["bge-small-zh-v1.5","bge-m3"])):
                for model in models:
                    invalid.append(({"engine":engine,"model":model,"revision":".."},"invalid model revision"))
            raw_invalid=[(b'{"model":"","ignored":1e999}',"model is required"),
                         (b'{"model":"","ignored":'+b"["*200+b"0"+b"]"*200+b"}","model is required")]
            eligible=[{"model":"tiny"},{"model":"a\n","name":"ok"},{"model":"Org/Model-1","name":None,"revision":"main"},
                      {"engine":"openvino","model":"base"},{"engine":"embedding","model":"bge-m3","name":"中文/测试"},
                      {"engine":"Embedding","model":"bge-m3","name":"ok"},{"model":"Org/Repo","revision":""},
                      {"model":"x","name":"a"*64,"revision":"a"*256},["cuda-whisper","tiny",None,None],
                      {"engine":"字","model":"tiny"},{"engine":"a b","model":"tiny"},{"engine":"x"*65,"model":"tiny"}]
            for gate in ("false","true"):
                f.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate,
                    SUBTITLE_WHISPER_MODEL_DIR=str(model_root),VIDEOROLL_V2_TEST_HF_BASE=origin,
                    VIDEOROLL_V2_ALLOW_TEST_HF_LOOPBACK="true")
                batch=[]
                for binary in (f.RUST,f.C):batch.extend([f.start(binary,root,db),read.service(binary,root,db)])
                instances.extend(batch)
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    def pair(raw,expected_status,mime="application/json"):
                        # Pre-screen the C response before every original
                        # Rust request. Never send an enabled plausible
                        # admission to Rust, even on a misclassified fixture.
                        b=post(batch[ci][2],prefix+P,headers,raw,mime)
                        assert b[0]==expected_status,(gate,raw[:120],b,expected_status)
                        a=post(batch[ri][2],prefix+P,headers,raw,mime)
                        assert not HITS and not model_root.exists(),(gate,raw[:120],a,b,list(HITS),model_root.exists())
                        return a,b
                    for status,cases in ((422,typed),(400,syntax)):
                        for raw in cases:
                            a,b=pair(raw,status)
                            assert a[:2]==b[:2]==(status,"text/plain"),(raw[:80],status,a,b)
                    for raw,msg in [(encode(body),msg) for body,msg in invalid]+raw_invalid:
                        expected=(409,"application/json",{"detail":"conflict: V1 model download disabled"}) if gate=="false" else (400,"application/json",{"detail":"invalid input: "+msg})
                        a,b=pair(raw,expected[0])
                        assert a==b==expected,(raw[:80],a,b,expected)
                    for body in eligible:
                        if gate=="false":
                            a,b=pair(encode(body),409)
                            assert a==b==(409,"application/json",{"detail":"conflict: V1 model download disabled"}),(body,a,b)
                        else:
                            b=post(batch[ci][2],prefix+P,headers,encode(body))
                            assert b==(501,"application/json",{"detail":"model download execution is not migrated"}),(body,b)
                    for raw in (b'{"model":1.1e308}',b'1.1e308'):
                        b=post(batch[ci][2],prefix+P,headers,raw)
                        assert b==(501,"application/json",{"detail":"model download execution is not migrated"}),b
                    a,b=pair(b"{}",415,"text/plain")
                    assert a[:2]==b[:2]==(415,"text/plain"),(a,b)
                    for idx in (ri,ci):assert post(batch[idx][2],prefix+P,{},b"{}")[0]==401
                    assert not HITS and not model_root.exists() and snapshot()==before
                    print("PASS",gate,prefix,len(typed),"typed",len(syntax),"syntax",
                          len(invalid)+len(raw_invalid),"gate/error cases",len(eligible)+2,"holds/gates; zero filesystem/model/DB effects",flush=True)
                assert post(batch[3][2],P,{"x-videoroll-internal-token":"bad"},b"{}")[0]==403
                for i in reversed(batch):f.stop(i);instances.remove(i)
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        trap.shutdown();trap.server_close()
if __name__=="__main__":main()
