"""Actual Rust/default C/test-only C route; only random local mock is dialed."""
import json
import pathlib
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
from cryptography.fernet import Fernet

P="/subtitle/translate/model-providers/"
original_env=fixture.env_for

class Mock:
    def __init__(self):
        self.hits=[];self.mode="good";self.data={"data":[]};outer=self
        class Handler(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_GET(self):
                outer.hits.append((self.path,self.headers.get("Authorization")))
                if outer.mode=="redirect":
                    self.send_response(302);self.send_header("Location","http://127.0.0.1:%d/redirected"%outer.server.server_port);self.end_headers();return
                if outer.mode=="http_error":
                    self.send_response(401);self.end_headers();return
                if outer.mode=="large_stream":
                    self.send_response(200);self.end_headers()
                    try:self.wfile.write(b" "*2097153)
                    except (BrokenPipeError,ConnectionResetError):pass
                    return
                if outer.mode=="deep":
                    b=b'{"data":[],"ignored":'+b"["*6000+b"1"+b"]"*6000+b"}"
                    self.send_response(200);self.send_header("Content-Length",str(len(b)));self.end_headers();self.wfile.write(b);return
                if outer.mode=="large":
                    self.send_response(200);self.send_header("Content-Length",str(2097153));self.end_headers();return
                b=b"{broken" if outer.mode=="bad_json" else json.dumps(outer.data,ensure_ascii=False).encode()
                self.send_response(200);self.send_header("Content-Length",str(len(b)));self.end_headers()
                try:self.wfile.write(b)
                except BrokenPipeError:pass
        self.server=ThreadingHTTPServer(("127.0.0.1",0),Handler)
        self.thread=threading.Thread(target=self.server.serve_forever,daemon=True);self.thread.start()
    def close(self):self.server.shutdown();self.server.server_close();self.thread.join()

def main():
    instances=[];mock=Mock()
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-model-catalog-") as tmp:
            root=pathlib.Path(tmp);key=Fernet.generate_key()
            keyfile=root/"fake-fernet.key";keyfile.write_bytes(key);keyfile.chmod(0o600)
            crypt=Fernet(key).encrypt(b"fixture-secret").decode()
            other=Fernet(Fernet.generate_key()).encrypt(b"wrong-secret").decode()
            base=f"http://127.0.0.1:{mock.server.server_port}"
            fixture.env_for=lambda home,db:dict(original_env(home,db),VIDEOROLL_FERNET_KEY_PATH=str(keyfile),
                VIDEOROLL_V2_ALLOW_TEST_MODEL_CATALOG_LOOPBACK="true",HTTP_PROXY=base,ALL_PROXY=base,NO_PROXY="")
            for name,binary in (("rust",fixture.RUST),("default",fixture.C),("test",fixture.ROOT/"backend/c/.deps/cmake-test-remote-catalog/videoroll-c")):
                home=root/name;home.mkdir();instances.append(fixture.start(binary,home,db))
            def call(i,id,auth=True):
                return read.call(instances[i][2],"/api/v1"+P+quote(id,safe="")+"/remote-models",read.API if auth else {})
            def save(rows):
                payload=json.dumps({"providers":rows})
                fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',"+fixture.literal(payload)+"::jsonb,7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
            def item(id,url,token=""):
                return {"id":id,"name":id,"base_url":url,"api_key_enc":token,"api_type":"openai","models":[]}
            rows=[item("plain",base+"/api/v1","dbplain:v1:fixture-secret"),
                  item("encrypted",base+"/api",crypt),item("wrong-key",base,other),
                  item("none",base,""),item("newline",base,"dbplain:v1:bad\r\nkey"),
                  item("edge-token",base,"dbplain:v1:"+"x"*8192),
                  item("large-token",base,"dbplain:v1:"+"x"*8193),
                  item("control-token",base,Fernet(key).encrypt(b"bad\x01token").decode()),
                  item("public", "https://example.com/v1","gAAAAbogus"),
                  item("restricted","https://169.254.169.254/v1","gAAAAbogus"),
                  item("http-private","http://169.254.169.254","gAAAAbogus"),
                  item("bad-creds",base.replace("http://","http://user:pass@")),
                  item("query",base+"?debug=1"),item("fragment",base+"#fragment"),
                  item("missing-url",None),item("empty","")]
            save(rows)
            before=fixture.sql("SELECT value_json::text||version FROM app_settings WHERE key='subtitle.model_providers'")
            for id in ("missing","invalid!","restricted","http-private","bad-creds","query","fragment","missing-url","empty"):
                a=call(0,id);b=call(1,id);c=call(2,id)
                assert a==b==c,(id,a,b,c)
            for i in range(3):assert call(i,"plain",False)[0]==401
            assert call(1,"public")== (501,{"detail":"remote model public HTTPS transport not migrated"})
            assert call(2,"public")== (501,{"detail":"remote model public HTTPS transport not migrated"})
            assert call(1,"plain")== (400,{"detail":"invalid input: remote model catalog requires HTTPS public origin"})
            assert not mock.hits,"default C and rejected targets must not touch mock"
            services=[]
            for name,binary in (("rust",fixture.RUST),("default",fixture.C),
                                ("test",fixture.ROOT/"backend/c/.deps/cmake-test-remote-catalog/videoroll-c")):
                home=root/(name+"-service");home.mkdir()
                svc=read.service(binary,home,db);services.append(svc);instances.append(svc)
            def hmac_call(i,id,headers=read.HEADER):
                return read.call(services[i][2],P+quote(id,safe="")+"/remote-models",headers)
            assert hmac_call(1,"plain")== (400,{"detail":"invalid input: remote model catalog requires HTTPS public origin"})
            assert hmac_call(1,"public")==hmac_call(2,"public")== (501,{"detail":"remote model public HTTPS transport not migrated"})
            for i in range(3):assert hmac_call(i,"plain",{})[0]==401
            assert not mock.hits,"default/rejected HMAC must not touch mock"
            mock.data={"data":[{"id":"z","top_provider":{"context_length":"1000","max_completion_tokens":100}},
                               {"id":"a","context_window":1000,"max_output_tokens":1000},
                               {"id":"a","context_length":500},{"id":"b","max_output_tokens":"800"},
                               {"id":"empty-limits","max_model_len":0},{"id":"限"*256,"context_length":"9007199254740991"},
                               {"id":"长"*257,"max_output_tokens":1},{"id":"null\x00model","context_length":12},
                               {"id":"negative","context_length":-1},{"id":"float","max_output_tokens":1.2},
                               {"id":"overflow","max_output_tokens":"9007199254740992"}]}
            def pair(id,expected=None):
                a=call(0,id);b=call(2,id)
                assert a==b,(id,a,b)
                if expected is not None:assert a[0]==expected,(id,a)
                return a
            for id,path in (("plain","/api/v1/models"),("encrypted","/api/v1/models"),("none","/v1/models")):
                start=len(mock.hits);status,data=pair(id,200)
                assert data["models"]==sorted(data["models"]) and data["details"]["a"]=={"context_window":1000,"max_output_tokens":None}
                assert mock.hits[start:]==[(path,None if id=="none" else "Bearer fixture-secret")]*2,mock.hits[start:]
            for id,path in (("encrypted","/api/v1/models"),("none","/v1/models")):
                start=len(mock.hits)
                a,b=hmac_call(0,id),hmac_call(2,id)
                assert a==b and a[0]==200,(id,a,b)
                assert mock.hits[start:]==[(path,None if id=="none" else "Bearer fixture-secret")]*2
            count=len(mock.hits);pair("edge-token",200)
            assert len(mock.hits)==count+2 and all(hit[0]=="/v1/models" and len(hit[1])==8192+7 for hit in mock.hits[count:])
            count=len(mock.hits)
            for id,want in (("wrong-key",502),("newline",400),("large-token",400),("control-token",502)):pair(id,want)
            assert len(mock.hits)==count
            mock.data={"data":[{"id":f"m{i:03d}","context_length":i+1} for i in reversed(range(510))]}
            status,data=pair("none",200);assert len(data["models"])==200 and data["models"][0]=="m010"
            for mode,want in (("redirect",502),("http_error",502),("large",400),("large_stream",400),("deep",502),("bad_json",502)):
                mock.mode=mode;count=len(mock.hits);pair("none",want)
                assert len(mock.hits)==count+2 and all(hit[0]=="/v1/models" for hit in mock.hits[count:])
            mock.mode="good";mock.data={"not_data":[]};pair("none",400)
            assert before==fixture.sql("SELECT value_json::text||version FROM app_settings WHERE key='subtitle.model_providers'")
            save([item(f"p{i}",base) for i in range(201)])
            for i in range(3):assert call(i,"p1")== (400,{"detail":"invalid input: provider catalog exceeds configured limit"})
            print("PASS actual browser/HMAC auth/default no-wire refusal, bounded private mock Rust/C catalog parity, encrypted synthetic tokens, HTTP/redirect/budget errors and no DB writes",flush=True)
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        mock.close()
if __name__=="__main__":main()
