"""Actual dual-entry validation-only C HTTP partial; no model transport or
credential resolution. Invalid Rust cases must reject before any mock call."""
import copy,json,subprocess,tempfile,threading,socket,http.client,pathlib,os
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from bilibili_type_core_differential import setting
P="/subtitle/translate/test"
class Mock(BaseHTTPRequestHandler):
    def do_POST(self):
        self.server.calls+=1
        self.rfile.read(int(self.headers["Content-Length"]))
        raw=json.dumps({"choices":[{"message":{"content":"{\"translation\":\"mock\"}"}}]}).encode()
        self.send_response(200);self.send_header("Content-Type","application/json");self.send_header("Content-Length",str(len(raw)));self.end_headers();self.wfile.write(raw)
    def log_message(self,*args):pass
def call(port,prefix,headers,raw,ctype="application/json"):
    h=dict(headers)
    if ctype is not None:h["Content-Type"]=ctype
    if not isinstance(raw,str):raw=json.dumps(raw,ensure_ascii=False)
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{prefix+P}",method="POST",data=raw.encode(),headers=h),timeout=12)
    except HTTPError as err:r=err
    with r:
        b=r.read()
        try:b=json.loads(b)
        except ValueError:b=b.decode(errors="replace")
        return r.status,b
def raw_mime(port,prefix,headers,value):
    body=b'{"text":"test"}'
    head=f"POST {prefix+P} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
    request=head+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"Content-Type: "+value+b"\r\n\r\n"+body
    with socket.create_connection(("127.0.0.1",port),timeout=10) as s:
        s.sendall(request)
        try:r=http.client.HTTPResponse(s);r.begin();r.read();return r.status
        except (OSError,http.client.HTTPException):return None
def snapshot():
    return f.sql("SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s WHERE key IN ('subtitle.auto_profile','subtitle.translate','subtitle.model_providers')),'usage',(SELECT count(*) FROM ai_usage_events))::text")
def large_setting(key,value):
    sql="INSERT INTO app_settings(key,value_json,version) VALUES("+f.literal(key)+","+f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json"
    subprocess.run(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1"],
                   input=sql,text=True,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
def fingerprint():
    return f.sql("SELECT jsonb_build_object('settings',md5((SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s WHERE key IN ('subtitle.auto_profile','subtitle.translate','subtitle.model_providers'))::text),'usage',(SELECT count(*) FROM ai_usage_events))::text")
def oversized_metadata(rust,c,prefix,headers,profile,entry,mock):
    huge="x"*(2*1024*1024+17)
    zeros="0"*(2*1024*1024+17)
    nested=0
    for _ in range(200):nested={"x":nested}
    valid={"id":"m"}
    models=[
       (dict(valid,context_window=nested,max_output_tokens=101),500,True),
       (dict(valid,context_window=huge,max_output_tokens=101),501,False),
       (dict(valid,context_window="+"+zeros+"100",max_output_tokens=101),400,True),
       (dict(valid,context_window=100,max_output_tokens="+"+zeros+"101"),400,True),
       (dict(valid,context_window=10.0,max_output_tokens=11),501,False),
       (dict(valid,context_window="000100\n",max_output_tokens=101),501,False)]
    for model,expected,compare in models:
        large_setting("subtitle.auto_profile",profile);large_setting("subtitle.translate",{})
        large_setting("subtitle.model_providers",{"providers":[dict(entry,models=[model])]})
        before=fingerprint();mock.calls=0
        b=call(c,prefix,headers,{"text":"bounded metadata"})
        assert b[0]==expected,(b,expected)
        if compare:
            a=call(rust,prefix,headers,{"text":"bounded metadata"});assert a==b,(a,b)
        assert fingerprint()==before and mock.calls==0
    for prof,status in [(dict(profile,translate_provider=huge),502),(dict(profile,translate_model_id=huge),501),(dict(profile,translate_provider=nested),500)]:
        large_setting("subtitle.auto_profile",prof);large_setting("subtitle.model_providers",{"providers":[entry]})
        before=fingerprint();mock.calls=0
        b=call(c,prefix,headers,{"text":"bounded mode"})
        assert b[0]==status
        if status==500:assert call(rust,prefix,headers,{"text":"bounded mode"})==b
        assert fingerprint()==before and mock.calls==0
    print("PASS SQL-bounded malformed/nested/oversize metadata, long leading-zero token parity, mode/id bound, no calls/writes",prefix,flush=True)
def whole_value_qualification(rust,c,prefix,headers,profile,entry,mock):
    keys=("subtitle.translate","subtitle.auto_profile","subtitle.model_providers")
    invalid=(500,{"detail":"internal server error"})
    held=(501,{"detail":"translation test model transport is not migrated yet"})
    deep="["*200+"0"+"]"*200
    def reset(prof=profile):
        setting(keys[0],{});setting(keys[1],prof)
        setting(keys[2],{"providers":[entry]})
    def inject(key,raw):
        # Raw SQL numeric syntax is required: JSONB stores 1e309, while
        # Rust's complete Value decode cannot represent it in f64.
        f.sql(f"UPDATE app_settings SET value_json=jsonb_set(value_json,ARRAY['ignored'],"
              f"{f.literal(raw)}::jsonb) WHERE key={f.literal(key)}")
    def check(expected,body={"text":"qualified"},paired=True):
        before=fingerprint();mock.calls=0
        b=call(c,prefix,headers,body)
        assert b==expected,(b,expected)
        if paired:assert call(rust,prefix,headers,body)==b
        assert fingerprint()==before and mock.calls==0
    for key in keys:
        for raw in ("1e309","-1e309",deep):
            reset();inject(key,raw);check(invalid)
        reset()
        f.sql(f"UPDATE app_settings SET value_json='1e309'::jsonb WHERE key={f.literal(key)}")
        check(invalid)
    # Body validation precedes malformed settings. Both settings/profile
    # precede mode; the catalog is only consulted on valid OpenAI selection.
    reset();inject(keys[0],"1e309")
    check((400,{"detail":"invalid input: text is required"}),{"text":""})
    reset(dict(profile,translate_provider="unsupported"));inject(keys[1],"1e309");check(invalid)
    reset(dict(profile,translate_provider="index_translate"));inject(keys[0],"1e309");check(invalid)
    reset(dict(profile,translate_provider="unsupported"));inject(keys[2],"1e309")
    check((502,{"detail":"upstream temporarily unavailable"}))
    reset(dict(profile,translate_model_id=""));inject(keys[2],"1e309")
    check((400,{"detail":"invalid input: select a model in the global model service settings"}))
    # Confirm valid ignored values do not block the original metadata guard.
    reset(dict(profile,translate_model_provider_id="missing"))
    inject(keys[2],'{"nested":[null,1e200,{"opaque":"fixture-only"}]}')
    check((404,{"detail":"resource not found: selected translation provider was removed"}))
    # Conservative holds are C-only. No valid Rust request is allowed
    # to reach credential resolution or the mock merely to prove a hold.
    for key in keys:
        reset();inject(key,"1.2e308");check(held,paired=False)
    reset()
    f.sql("UPDATE app_settings SET value_json=jsonb_set(value_json,ARRAY['ignored'],"
          "to_jsonb(repeat('x',8388609))) WHERE key='subtitle.translate'")
    check(held,paired=False)
    print("PASS 18 whole-Value/precedence exact pairs, 4 conservative no-wire holds",prefix,flush=True)

def main():
    mock=ThreadingHTTPServer(("127.0.0.1",0),Mock);mock.calls=0
    threading.Thread(target=mock.serve_forever,daemon=True).start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}"
    original=f.env_for;f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_INDEX_ENDPOINT=origin+"/index")
    instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-translate-test-partial-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (f.RUST,f.C):instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
            profile={"translate_provider":"openai","translate_model_provider_id":"p","translate_model_id":"m"}
            entry={"id":"p","base_url":origin+"/v1","api_key_enc":"gAAAAinvalid-synthetic","models":[{"id":"m"}]}
            def seed(prof=profile,catalog=None,settings=None):
                setting("subtitle.auto_profile",prof);setting("subtitle.translate",settings or {})
                setting("subtitle.model_providers",catalog if catalog is not None else {"providers":[entry]})
            cases=[]
            for body in [{"text":""},{"text":"　 "},{"text":"x"*2001},{"text":"中"*2001},{"text":"x","target_lang":"中"*27},
                         {"text":"x","style":"s\u0001"},{"text":False},{"text":None},'{"text":"a","text":"b"}',
                         "{","null",[1,"zh"],["a","zh","x","extra"]]:
                cases.append((body,profile,{"providers":[entry]},{},None))
            variants=[
               (dict(profile,translate_provider="mock"),[entry],{}),
               (dict(profile,translate_provider=""),[entry],{"default_provider":"noop"}),
               (dict(profile,translate_model_provider_id=""),[entry],{}),
               (dict(profile,translate_model_provider_id="legacy"),[entry],{}),
               (dict(profile,translate_model_model_id=""),[entry],{}), # overwritten below
               (dict(profile,translate_model_provider_id="index_translate"),[entry],{}),
               (dict(profile,translate_model_provider_id="missing"),[entry],{}),
               (dict(profile,translate_model_id="missing"),[entry],{}),
               (profile,[dict(entry,models=[]),entry],{}),
               (profile,[dict(entry,base_url=None)],{}),
               (profile,[dict(entry,api_type="unknown")],{}),
               (profile,[dict(entry,models=[{"id":"m","context_window":10,"max_output_tokens":10}])],{}),
               (profile,[dict(entry,models=[{"id":"m","context_window":"100","max_output_tokens":"+101"}])],{}),
               (profile,[entry]*201,{})]
            variants[4]=(dict(profile,translate_model_id=""),[entry],{})
            for prof,rows,settings in variants:cases.append(({"text":"test"},prof,{"providers":rows},settings,None))
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                fast=os.environ.get("VIDEOROLL_TRANSLATE_METADATA_ONLY")=="1"
                for i,(body,prof,catalog,settings,_) in enumerate([] if fast else cases):
                    seed(prof,catalog,settings);before=snapshot();mock.calls=0
                    a=call(instances[ri][2],prefix,headers,body)
                    b=call(instances[ci][2],prefix,headers,body)
                    assert a[0]==b[0] and a[0] in (400,404,422,502),(i,a,b)
                    if isinstance(a[1],dict):assert a==b,(i,a,b)
                    else:assert isinstance(b[1],str),(i,a,b)
                    assert before==snapshot() and mock.calls==0
                # Valid requests always501 even invalid Fernet or malformed
                # endpoint bytes; never read/decode/open key or URL.
                for prof,cat,st in [(profile,{"providers":[entry]},{}),
                    (profile,{"providers":[dict(entry,base_url="http://user:private@example.invalid")]},{}),
                    (dict(profile,translate_provider="index_translate"),{"providers":[entry]},{}),
                    (dict(profile,translate_provider=""),{"providers":[entry]},{"default_provider":"index_translate"})]:
                    seed(prof,cat,st);before=snapshot();mock.calls=0
                    for body in ({},{"text":"test"},'{"text":"test","ignored":'+"["*200+"0"+"]"*200+'}'):
                        assert call(instances[ci][2],prefix,headers,body)[0]==501
                    assert before==snapshot() and mock.calls==0
                seed();before=snapshot()
                for i in (ri,ci):
                    assert call(instances[i][2],prefix,{},{"text":"test"})[0]==401
                    if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},{"text":"test"})[0]==403
                assert call(instances[ri][2],prefix,headers,{"text":"test"},"text/plain")==call(instances[ci][2],prefix,headers,{"text":"test"},"text/plain")
                assert raw_mime(instances[ci][2],prefix,headers,b"application/json\0junk")==415
                assert raw_mime(instances[ci][2],prefix,headers,b"application/json; x")==415
                assert before==snapshot() and mock.calls==0
                if not fast:print("PASS",len(cases),"exact pre-secret invalid status/business DTO; type/syntax status, valid501 and no model/usage",prefix,flush=True)
                if os.environ.get("VIDEOROLL_TRANSLATE_METADATA_ONLY")!="regression":
                    oversized_metadata(instances[ri][2],instances[ci][2],prefix,headers,profile,entry,mock)
                    whole_value_qualification(instances[ri][2],instances[ci][2],prefix,headers,profile,entry,mock)
    finally:
        for i in reversed(instances):f.stop(i)
        mock.shutdown();mock.server_close()
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
