#!/usr/bin/env python3
"""Original Rust/C Upsert pre-model validation only; no valid Rust request.

Synthetic loopback trap proves no provider call; private PG proves no writes.
"""
import os,json,tempfile,pathlib,subprocess,threading
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
P="/subtitle/knowledge/items"
HITS=[]
class Trap(BaseHTTPRequestHandler):
    def do_POST(self):
        HITS.append(self.path);self.send_response(503);self.end_headers()
    def log_message(self,*args):pass
def post(port,path,headers,raw,mime="application/json"):
    h=dict(headers)
    if mime is not None:h["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{path}",method="POST",headers=h,data=raw),timeout=15)
    except HTTPError as e:r=e
    with r:
        text=r.read()
        try:body=json.loads(text)
        except ValueError:body=text.decode("utf-8","replace")
        return r.status,r.headers.get("Content-Type","").split(";")[0],body
def encode(obj):return json.dumps(obj,ensure_ascii=False).encode()
def snapshot():
    return fixture.sql("""SELECT md5(jsonb_build_array(
       (SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),
       (SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),
       (SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM ai_usage_events a))::text)""")
def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    thread=threading.Thread(target=trap.serve_forever,daemon=True);thread.start()
    try:
        db=fixture.initialize()
        config={"rag_embedding_provider":"openai","rag_embedding_model":"synthetic-trap","rag_embedding_openai":{"base_url":f"http://127.0.0.1:{trap.server_port}/v1"}}
        fixture.sql(f"INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',{fixture.literal(json.dumps(config))}::jsonb)")
        original=fixture.env_for
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-validate-") as temp:
            root=pathlib.Path(temp);before=snapshot()
            typed=[
               b"",b"{",b"null",b"1",b"true",b'""',
               b'{"term":null}',b'{"term":1}',b'{"translation":[]}',b'{"target_lang":{}}',
               b'{"aliases":null}',b'{"aliases":[1]}',b'{"sources":{}}',b'{"sources":null}',
               b'{"confidence":"1"}',b'{"confidence":true}',b'{"confidence":1e999}',b'{"status":null}',
               b'{"created_by":[]}',b'{"term":"x","term":"x"}',b'{"item_type":"bad","item_type":"bad"}',
               b'{"item_type":"\xff"}',b'[1]',b'["bad",1]',
               encode(["bad","zh","","","",[],"","","",[],1,"","",None])]
            semantic=[
               {},{"item_type":""},{"item_type":"TERM"},{"item_type":" term "},{"item_type":"bad","term":"X","translation":"Y"},
               {"term":"　\u0085 ","translation":"X"},{"term":"X","translation":"　"},
               {"item_type":"document"},{"item_type":"document","title":"　","content":"\t"},
               {"term":"X","translation":"Y","confidence":-0.01},{"term":"X","translation":"Y","confidence":1.01},
               {"term":"X","translation":"Y","sources":[None]},{"term":"X","translation":"Y","sources":[[]]},
               {"item_type":"invalid","confidence":2,"sources":[1]},
               {"term":"","translation":"","confidence":2,"sources":[1]},
               {"term":"X","translation":"","confidence":2,"sources":[1]},
               {"term":"X","translation":"Y","confidence":2,"sources":[1]},
               {"item_type":"document","content":"","title":"","confidence":2,"sources":[1]},
               {"item_type":"bad","unknown":{"opaque":["anything"]}},
               [],["bad"],["term","zh","X",""],["document"]]
            valid=[{"term":"synthetic","translation":"fixture"},{"item_type":"document","title":"Title"},
                   {"item_type":"document","content":"Content","confidence":0,"sources":[{}]},
                   {"term":"x","translation":"y","confidence":1,"aliases":["a","  "],"sources":[{"unknown":None}]}]
            deep=[]
            for depth in (124,125,126,127,128,200):
                nested=0
                for _ in range(depth):nested=[nested]
                deep.append(encode({"item_type":"bad","sources":[{"nested":nested}]}))
            nested=0
            for _ in range(200):nested=[nested]
            unknown=encode({"item_type":"bad","ignored":nested})
            for gate in ("false","true"):
                fixture.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate,SUBTITLE_RAG_EMBEDDING_API_KEY="synthetic-trap-key")
                batch=[]
                for binary in (fixture.RUST,fixture.C):
                    batch.append(fixture.start(binary,root,db));batch.append(read.service(binary,root,db))
                instances.extend(batch)
                pairs=((0,2,"/api/v1",read.API),(1,3,"",read.HEADER))
                def compare(raw,expected=None,mime="application/json",semantic_exact=False):
                    for ri,ci,prefix,headers in pairs:
                        a=post(batch[ri][2],prefix+P,headers,raw,mime)
                        b=post(batch[ci][2],prefix+P,headers,raw,mime)
                        assert a[0]==b[0] and (expected is None or a[0]==expected),(gate,raw[:120],a,b)
                        assert a[1]==b[1],(gate,raw[:120],a,b)
                        if semantic_exact or a[1]=="application/json":assert a==b,(gate,raw[:120],a,b)
                        assert not HITS and snapshot()==before,(gate,raw[:120],HITS)
                    return a
                for raw in typed:
                    a=compare(raw)
                    assert a[0] in (400,422),(raw,a)
                for body in semantic:
                    a=compare(encode(body),409 if gate=="false" else 400,semantic_exact=True)
                for raw in deep:
                    a=compare(raw)
                    assert a[0] in (400,409,422),(raw[:40],a)
                compare(unknown,409 if gate=="false" else 400,semantic_exact=True)
                for mime in ("text/plain","application/json;broken",None):
                    compare(b"{}",415,mime)
                for mime in ("application/problem+json","application/json; charset=utf-8"):
                    compare(b"{}",409 if gate=="false" else 400,mime,semantic_exact=True)
                for body in valid:
                    if gate=="false":compare(encode(body),409,semantic_exact=True)
                    else:
                        for _,ci,prefix,headers in pairs:
                            a=post(batch[ci][2],prefix+P,headers,encode(body))
                            assert a==(501,"application/json",{"detail":"knowledge write requires embedding and persistence parity"}),a
                for ri,ci,prefix,headers in pairs:
                    for i in (ri,ci):assert post(batch[i][2],prefix+P,{},encode({}))[0]==401
                assert post(batch[3][2],P,{"x-videoroll-internal-token":"wrong"},b"{}")[0]==403
                assert not HITS and snapshot()==before
                print("PASS",gate,len(typed),"typed/syntax",len(semantic),"semantic/default",len(deep),"depth, MIME/auth, valid501 or disabled409; zero model calls and DB changes",flush=True)
                for i in reversed(batch):fixture.stop(i);instances.remove(i)
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        trap.shutdown();trap.server_close()
if __name__=="__main__":main()
