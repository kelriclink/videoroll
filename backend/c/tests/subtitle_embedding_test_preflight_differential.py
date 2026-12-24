#!/usr/bin/env python3
"""Actual Rust/C embedding-test typed preflight; no enabled valid Rust calls."""
import pathlib,subprocess,tempfile,threading,json
from http.server import ThreadingHTTPServer
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_knowledge_validate_differential import Trap,HITS,snapshot,post,encode

P="/subtitle/embedding/test"
SECRET="synthetic-embedding-input-never-echo"
def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    threading.Thread(target=trap.serve_forever,daemon=True).start()
    origin=f"http://127.0.0.1:{trap.server_port}/v1"
    try:
        db=f.initialize()
        cfg={"rag_embedding_provider":"openai","rag_embedding_model":"synthetic-model",
             "rag_embedding_openai":{"base_url":origin,"api_key_enc":"dbplain:v1:"+SECRET}}
        f.sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',"+f.literal(json.dumps(cfg))+"::jsonb)")
        with tempfile.TemporaryDirectory(prefix="vr-embedding-test-preflight-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (f.RUST,f.C):instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
            before=snapshot()
            blank=[""]+[None]*8
            typed=[b"null",b"1",b"true",b'""',b"[]",b'[""]',encode(blank[:-1]),
                   b'{"text":null}',b'{"text":1}',b'{"text":[]}',
                   b'{"text":"","text":""}',b'{"text":"","provider":null,"provider":null}',
                   b'{"text":"","timeout_seconds":"1"}',b'{"text":"","timeout_seconds":true}',
                   b'{"text":"","dimensions":false}',b'{"text":"","dimensions":-1}',
                   b'{"text":"","dimensions":-0}',b'{"text":"","dimensions":0.0}',
                   b'{"text":"","dimensions":1e0}',b'{"text":"","dimensions":18446744073709551616}',
                   b'{"text":"","dimensions":"1"}',b'{"text":"","text":1e309}',
                   b'{"text":"","provider":"x","provider":1e309}',b'{"text":1.5}',
                   encode(["",None,None,None,None,"1",None,None,None])]
            for key in ("provider","model","api_key","base_url","model_dir","device"):
                typed.extend([encode({"text":"",key:False}),encode({"text":"",key:[]})])
            syntax=[b"",b"{",b'{"text":"\xff"}',b'{"text":""}\x00',
                    b'{"text":"","timeout_seconds":1e309}',b'{"text":"","dimensions":1e309}',
                    encode(blank+[None]),b'{"text":"","unknown":01}',b'1e309',
                    b'{"text":1e309}',b'{"text":"","provider":1e309}',
                    b'{"text":"","api_key":1e309}',b'[1e309,null,null,null,null,null,null,null,null]']
            semantic=[
                ({"text":""},"text is required"),
                ({"text":" \u0085\u3000\n"},"text is required"),
                ({"text":"","api_key":SECRET,"base_url":"not resolved","model":"","timeout_seconds":-9,
                   "dimensions":0,"provider":"unknown","device":"","model_dir":""},"text is required"),
                ({"text":"","provider":None,"model":None,"api_key":None,"base_url":None,
                   "timeout_seconds":None,"model_dir":None,"dimensions":None,"device":None},"text is required"),
                ({"text":"","dimensions":18446744073709551615},"text is required"),
                ({"text":"","timeout_seconds":-0.0},"text is required"),
                ({"text":"","timeout_seconds":1.25e-100},"text is required"),
                ({"text":"🧪"*2001},"text too long (max 2000 chars)"),
                ({"text":"　"+"字"*2001+"\t"},"text too long (max 2000 chars)"),
                (blank,"text is required"),
                (["", "openai", None,SECRET,origin,-1,"/never/read",0,"CPU"],"text is required")]
            raw_semantic=[
                (b'{"text":"","unknown":'+b"["*200+b"0"+b"]"*200+b"}","text is required"),
                (b'{"text":"","unknown":1e999}',"text is required"),
                (b'{"text":"","unknown":1,"unknown":2}',"text is required")]
            holds=[{},{"text":"ok"},{"text":"🧪"*2000},{"text":"\u0000"},
                   {"text":"ok","model":"","api_key":SECRET,"base_url":"invalid","timeout_seconds":0,"dimensions":0},
                   {"text":"ok","provider":"local","model_dir":"/never/read"},
                   ["ok"]+[None]*8,{"text":"","timeout_seconds":1.1e308},
                   {"text":"","provider":1.1e308},1.1e308]
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                def pair(raw,mime="application/json"):
                    a=post(instances[ri][2],prefix+P,headers,raw,mime)
                    b=post(instances[ci][2],prefix+P,headers,raw,mime)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    assert not HITS
                    return a,b
                for expected,cases in ((422,typed),(400,syntax)):
                    for raw in cases:
                        a,b=pair(raw)
                        assert a[:2]==b[:2]==(expected,"text/plain"),(raw[:80],expected,a,b)
                for raw,message in [(encode(body),msg) for body,msg in semantic]+raw_semantic:
                    a,b=pair(raw)
                    assert a==b==(400,"application/json",{"detail":"invalid input: "+message}),(raw[:80],a,b)
                for body in holds:
                    b=post(instances[ci][2],prefix+P,headers,encode(body))
                    assert b==(501,"application/json",{"detail":"embedding test provider execution is not migrated"}),(body,b)
                a,b=pair(b"{}","text/plain")
                assert a[:2]==b[:2]==(415,"text/plain"),(a,b)
                for idx in (ri,ci):
                    assert post(instances[idx][2],prefix+P,{},b"{}")[0]==401
                assert not HITS and snapshot()==before
                print("PASS",prefix,len(typed),"typed and",len(syntax),"syntax,",
                      len(semantic)+len(raw_semantic),"exact pre-DB text errors,",len(holds),"C-only holds; zero model/DB changes",flush=True)
            assert post(instances[3][2],P,{"x-videoroll-internal-token":"bad"},b"{}")[0]==403
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        trap.shutdown();trap.server_close()
if __name__=="__main__":main()
