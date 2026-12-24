#!/usr/bin/env python3
"""Actual Rust/C multipart pre-model validation, no archive/model/row writes."""
import json,tempfile,pathlib,subprocess,threading,os,socket,time
from http.server import ThreadingHTTPServer
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
from subtitle_knowledge_validate_differential import Trap,HITS,snapshot,post
P="/subtitle/knowledge/import"
BOUND="vr-knowledge-import-fixture"
MIME="multipart/form-data; boundary="+BOUND
LIMIT=5*1024*1024
def form(fields):
    body=bytearray()
    for name,data,filename in fields:
        body+=f"--{BOUND}\r\nContent-Disposition: form-data; name=\"{name}\"".encode()
        if filename is not None:body+=f'; filename="{filename}"'.encode()
        body+=b"\r\n\r\n"+data+b"\r\n"
    return bytes(body+f"--{BOUND}--\r\n".encode())
def upload(data=b"{}",filename="fixture.json",*fields):
    return form([*fields,("file",data,filename)])
def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    thread=threading.Thread(target=trap.serve_forever,daemon=True);thread.start()
    try:
        db=fixture.initialize()
        cfg={"rag_embedding_provider":"openai","rag_embedding_model":"synthetic-trap","rag_embedding_openai":{"base_url":f"http://127.0.0.1:{trap.server_port}/v1"}}
        fixture.sql(f"INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',{fixture.literal(json.dumps(cfg))}::jsonb)")
        async_test.write.gate="false"
        original=fixture.env_for
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-import-") as tmp:
            root=pathlib.Path(tmp);before=snapshot()
            invalid=[
                (form([]),"knowledge import file missing"),
                (form([("domain",b"x",None)]),"knowledge import file missing"),
                (form([("unknown",b"x",None)]),"unexpected knowledge import form field"),
                (form([("file",b"{}", "a.json"),("file",b"{}", "b.json")]),"unexpected knowledge import form field"),
                (upload(b"{}","a.json",("import_format",b"a"*21,None)),"knowledge import form field too long"),
                (upload(b"{}","a.json",("target_lang",b"a"*41,None)),"knowledge import form field too long"),
                (upload(b"{}","a.json",("domain",b"a"*201,None)),"knowledge import form field too long"),
                (upload(b"{}","x"*256+".json"),"knowledge import form field too long"),
                (upload(b"{}","a.txt"),"knowledge import format must be csv, json, or srt"),
                (upload(b"{}","a.json",("import_format",b"xml",None)),"knowledge import format must be csv, json, or srt"),
                (upload(b"{}",None),"knowledge import format must be csv, json, or srt"),
                (upload(b"{}",".json"),"knowledge import format must be csv, json, or srt"),
                (upload(b"\xff","a.json"),"knowledge import file must be UTF-8"),
                (upload(b"{","a.json"),"invalid knowledge import JSON"),
                (upload(b"\xef\xbb\xbf{","A.JSON"),"invalid knowledge import JSON"),
                (upload(b"{}","a.json"),"JSON import must be an array or object with items array"),
                (upload(b'{"items":{}}',"a.json"),"JSON import must be an array or object with items array"),
                (upload(b'{"items":[],"items":42}',"a.json"),"JSON import must be an array or object with items array"),
                (upload(b"["+b",".join([b"{}"]*2001)+b"]","a.json"),"knowledge import contains more than 2000 items"),
                (upload(b"["*128+b"0"+b"]"*128,"a.json"),"invalid knowledge import JSON"),
                (upload(b"x\n\n"*100001,"a.srt"),"knowledge import contains more than 2000 items"),
                (upload(b"","a.csv"),"CSV import has no header"),
                (upload(b"\r\n\n","a.csv"),"CSV import has no header"),
                (upload(b"term,translation\nx\n","a.csv"),"invalid CSV row"),
                (upload(b"term,translation\nx,y,z\n","a.csv"),"invalid CSV row"),
                (upload(b"term,translation\n"+b"x,y\n"*2001,"a.csv"),"knowledge import contains more than 2000 items"),
                (upload(b"x"*(LIMIT+1),"a.json"),"knowledge import file exceeds 5 MiB"),
                (upload(b"x"*(LIMIT+1),"x"*256+".json"),"knowledge import file exceeds 5 MiB"),
                (upload(b"{}","a.txt",("import_format",b"csv",None),("import_format",b" XML ",None)),"knowledge import format must be csv, json, or srt"),
            ]
            valid=[
                upload(b'[{"term":"synthetic","translation":"fixture"}]',"a.json"),
                upload(b"1\r\n00:00:00,000 --> 00:00:01,000\r\ncue\r\n","a.srt"),
                upload(b"term,translation\nsynthetic,fixture\n","a.csv"),
                upload(b'[{},{"item_type":"bad"},{"term":"synthetic","translation":"fixture"}]',"a.json"),
                upload(b'[{"term":"x","translation":"y","confidence":1.000000000000001}]',"a.json"),
                upload(b'[{"ignored":1.1e308}]',"a.json"),
                upload(b'[{"term":"x","translation":"y","confidence":1.00000000000000001,"sources":[0]}]',"a.json"),
                upload(b'[{"term":"x","translation":"y","confidence":0.5,"sources":[0]}]',"a.json"),
            ]
            def result(fmt,parsed,skipped,errors=(),failed=None):
                return {"format":fmt,"parsed":parsed,"imported":0,"failed":len(errors) if failed is None else failed,
                        "skipped":skipped,"ids":[],"errors":[{"row":str(i),"error":"invalid input: "+msg} for i,msg in errors]}
            def json_upload(data):return upload(json.dumps(data,ensure_ascii=False).encode(),"a.json")
            no_effect=[
                (upload(b"[]","a.txt",("import_format",b" JSON ",None)),result("json",0,0)),
                (upload(b"\xef\xbb\xbf[]","a.JSON"),result("json",0,0)),
                (upload(b"[]","a.csv",("import_format",b"csv",None),("import_format",b"auto",None)),result("csv",0,0)),
                (upload(b"term,translation\n","a.csv"),result("csv",0,0)),
                (upload(b"1\r\n00:00:00,000 --> 00:00:01,000\r\n\r\n","a.srt"),result("srt",0,0)),
                (upload(b"","a.srt"),result("srt",0,0)),
                (json_upload([None,1,"x",[],True]),result("json",0,0)),
                (json_upload({"items":[{},None,{"term":"x"},{"item_type":"document","content":"　"}]}),result("json",3,3)),
                (json_upload([{"term":"　","translation":"x"},{"translation":"x"},{"item_type":None}]),result("json",3,3)),
                (upload(b'{"items":[{"term":"eligible","translation":"x"}],"items":[{}]}',"a.json"),result("json",1,1)),
                (upload(b'[{"term":"eligible","term":"","translation":"x"}]',"a.json"),result("json",1,1)),
                (upload(b"term,translation\n ,x\nx, \n","a.csv"),result("csv",2,2)),
                (json_upload([{},None,{"item_type":"bad"},{"term":"x","translation":"y","aliases":7},
                             {"term":"x","translation":"y","sources":[0]},{"term":"x","translation":"y","confidence":2},
                             {"term":"x","translation":"y","confidence":-1}]),
                 result("json",6,1,[(2,"item_type must be term or document"),(3,"knowledge import item schema invalid"),
                     (4,"sources must contain objects"),(5,"confidence must be between 0 and 1"),(6,"confidence must be between 0 and 1")])),
                (json_upload([{"term":"x","translation":"y","confidence":2,"sources":[0]}]),
                 result("json",1,0,[(1,"confidence must be between 0 and 1")])),
                (upload(b"item_type,term,translation,confidence\nterm,x,y,0.5\n","a.csv"),
                 result("csv",1,0,[(1,"knowledge import item schema invalid")])),
                (json_upload([{}]+[{"item_type":"bad"}]*53+[None,{}]),
                 result("json",55,2,[(i,"item_type must be term or document") for i in range(2,52)],53)),
            ]
            for gate in ("false","true"):
                fixture.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate,SUBTITLE_RAG_EMBEDDING_API_KEY="synthetic-trap")
                batch=[]
                for binary in (fixture.RUST,fixture.C):
                    batch.append(fixture.start(binary,root,db));batch.append(read.service(binary,root,db))
                instances.extend(batch)
                pairs=((0,2,"/api/v1",read.API),(1,3,"",read.HEADER))
                def compare(raw,code,msg,mime=MIME):
                    for ri,ci,prefix,headers in pairs:
                        a=post(batch[ri][2],prefix+P,headers,raw,mime)
                        b=post(batch[ci][2],prefix+P,headers,raw,mime)
                        assert a==b and a[0]==code,(gate,raw[:90],a,b)
                        if msg:assert a[2]=={"detail":msg},(gate,a,msg)
                        assert not HITS
                    assert snapshot()==before
                for raw,msg in invalid:
                    if gate=="true":compare(raw,400,"invalid input: "+msg)
                    elif len(raw)<=65536:compare(raw,409,"conflict: V1 knowledge writes disabled")
                for raw,want in no_effect:
                    if gate=="false":compare(raw,409,"conflict: V1 knowledge writes disabled")
                    else:
                        for ri,ci,prefix,headers in pairs:
                            a=post(batch[ri][2],prefix+P,headers,raw,MIME)
                            b=post(batch[ci][2],prefix+P,headers,raw,MIME)
                            assert a==b==(200,"application/json",want),(raw[:90],a,b,want)
                            assert not HITS and snapshot()==before
                for raw in valid:
                    if gate=="false":compare(raw,409,"conflict: V1 knowledge writes disabled")
                    else:
                        for _,ci,prefix,headers in pairs:
                            result=post(batch[ci][2],prefix+P,headers,raw,MIME)
                            assert result==(501,"application/json",{"detail":"knowledge import requires parser, embedding and persistence parity"}),result
                for ri,ci,prefix,headers in pairs:
                    for i in (ri,ci):
                        assert post(batch[i][2],prefix+P,{},valid[0],MIME)[0]==401
                        assert post(batch[i][2],prefix+P,headers,b"{}","application/json")[0]==400
                assert post(batch[3][2],P,{"x-videoroll-internal-token":"bad"},valid[0],MIME)[0]==403
                if gate=="true":
                    for _,ci,prefix,headers in pairs:
                        port=batch[ci][2];raw=valid[0]
                        wire=f"POST {prefix+P} HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: {MIME}\r\nContent-Length: {len(raw)}\r\n"
                        for k,v in headers.items():wire+=f"{k}: {v}\r\n"
                        held=socket.create_connection(("127.0.0.1",port),timeout=5)
                        try:
                            held.sendall(wire.encode()+b"\r\n"+raw[:8]);time.sleep(.2)
                            assert post(port,prefix+P,headers,raw,MIME)[0]==503
                            async_test.health(port)
                        finally:held.close()
                        for _ in range(30):
                            result=post(port,prefix+P,headers,raw,MIME)
                            if result[0]==501:break
                            assert result[0]==503,result
                            time.sleep(.05)
                        else:raise AssertionError("receive slot leaked after disconnect")
                    print("PASS partial receive saturation / health / disconnect releases slot",flush=True)
                assert not HITS and snapshot()==before
                print("PASS",gate,sum(1 for raw,_ in invalid if gate=="true" or len(raw)<=65536),"metadata/JSON/SRT/size rejects exact,",len(no_effect),"no-effect receipts gated or exact, eligible/uncertain gated or501, MIME/auth, no model/DB writes",flush=True)
                for i in reversed(batch):fixture.stop(i);instances.remove(i)
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        trap.shutdown();trap.server_close()
if __name__=="__main__":main()
