"""Build an isolated Rust oracle from the original pure functions, not a Python rewrite.
No HTTP, database, authentication, production secrets, or live grant issuance.
"""
import json
import os
import pathlib
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_desktop_grants_policy_driver"
SOURCE=(ROOT/"rust/src/desktop_grants_v1.rs").read_text()
AUTH=(ROOT/"rust/src/auth.rs").read_text()

def portion(text,begin,end):
    a=text.index(begin);b=text.index(end,a)
    return text[a:b]

def oracle_source():
    funcs=portion(SOURCE,"#[derive(Deserialize)]","async fn cookie(")
    funcs+=portion(SOURCE,"fn token()","async fn create(")
    funcs+=portion(SOURCE,"struct Scope {","async fn check(")
    funcs+=portion(AUTH,"pub(crate) fn cookie_from_headers(","pub async fn password_hash(")
    create=portion(SOURCE,"    let body: GrantRequest =","    let owner = fingerprint")
    # Extract conditions/branch expressions directly from original check;
    # substitute pure decision labels for transactional SQL side effects.
    match_subject=portion(SOURCE,'if status != "active"',' {\n        return Err')
    match_scope=portion(SOURCE,'if data.get("desktop_type")','\n    {\n        return Err')
    counts=portion(SOURCE,"        let limit = data","        if !(1..=12)")
    invalid=portion(SOURCE,"        if !(1..=12)","            sqlx::query(")
    invalid=invalid.replace('        if !(1..=12)', '        if !(1..=12)',1)
    success=portion(SOURCE,'        let status = if count + 1 >= limit','        sqlx::query(')
    assert 'if exp <= Utc::now()' in SOURCE
    return '''
use base64::{Engine,engine::general_purpose::URL_SAFE_NO_PAD};
use http::{HeaderMap,HeaderName,HeaderValue,header};
use serde::Deserialize;
use serde_json::{Value,json};
use sha2::{Digest,Sha256};
use subtle::ConstantTimeEq;
use url::Url;
use uuid::Uuid;
use std::io::{self,BufRead};
const COOKIE_NAME:&str="videoroll_admin_device";
#[derive(Debug)] enum AppError {Invalid(String),Forbidden(String),TooLarge(String)}
type AppResult<T>=Result<T,AppError>;
'''+funcs+'''
fn error(e:AppError)->Value {
 let text=match e {AppError::Invalid(s)|AppError::Forbidden(s)|AppError::TooLarge(s)=>s};
 let code=match text.as_str(){
 "invalid desktop grant payload"=>"invalid_payload","desktop resource_id length invalid"=>"resource_length",
 "unsupported desktop type"=>"unsupported_type","desktop resource_id must be a UUID"=>"invalid_uuid",
 "desktop path is not authorized"=>"path_forbidden","desktop grant is required"=>"grant_required",
 "desktop resource is invalid"=>"resource_invalid","desktop grant is invalid or expired"=>"grant_invalid",
 "desktop grant payload too large"=>"too_large",_=>"internal"};
 json!({"result":code})
}
fn create_policy(raw:&[u8])->AppResult<Value>{
 if raw.len()>4096{return Err(AppError::TooLarge("desktop grant payload too large".into()))}
'''+create+'''
 Ok(json!({"result":"ok","kind":desktop_type,"resource":resource_id}))
}
fn add(h:&mut HeaderMap,key:&str,v:&Value){
 if let Some(s)=v.as_str(){if let Ok(x)=HeaderValue::from_bytes(s.as_bytes()){h.append(HeaderName::from_bytes(key.as_bytes()).unwrap(),x);}}
}
fn scope_policy(v:&Value)->AppResult<Value>{
 let mut h=HeaderMap::new();add(&mut h,"x-original-uri",&v["uri"]);add(&mut h,"x-desktop-grant",&v["grant"]);add(&mut h,"x-desktop-resource",&v["resource"]);
 let s=parse_scope(&h)?;
 if s.token.len()>1024{return Err(AppError::Forbidden("desktop grant is invalid or expired".into()))}
 Ok(json!({"result":"ok","kind":s.desktop_type,"resource":s.resource_id,"hash":hash(&s.token),"consume":s.consume}))
}
fn fence(v:&Value)->Value {
 let decision=|s:&str,n:i64|json!({"decision":s,"count":n});
 if v["found"]!=true{return decision("deny",-1)}
 let subject=v["subject"].as_str().unwrap_or("");
 let owner=v["owner"].as_str().unwrap_or("").to_owned();
 let status=v["status"].as_str().unwrap_or("");
 '''+match_subject+''' { return decision("deny",-1); }
 if v["expired"]==true{return decision("expire",-1)}
 let scope=Scope{desktop_type:if v["kind"]=="publish"{"publish"}else{"login"},resource_id:v["id"].as_str().unwrap().to_owned(),token:String::new(),consume:v["consume"]==true};
 let data:Value=serde_json::from_str(v["scope"].as_str().unwrap()).unwrap();
 '''+match_scope+''' { return decision("deny",-1); }
 if scope.consume {
 '''+counts+invalid+'''
 return decision(if status=="revoked" && error=="invalid_scope" {"revoke"}else{"exhausted"},-1);
 }
 '''+success+'''
 return decision(if status=="consumed"{"consume_final"}else{"consume_active"},count+1)
 }
 decision("static",-1)
}
fn run(v:&Value)->Value{
 match v["op"].as_str().unwrap(){
 "create"=>create_policy(v["body"].as_str().unwrap().as_bytes()).unwrap_or_else(error),
 "scope"=>scope_policy(v).unwrap_or_else(error),
 "hash"=>json!(hash(v["raw"].as_str().unwrap())),
 "fingerprint"=>json!(fingerprint(v["raw"].as_str().unwrap())),
 "cookie"=>{let mut h=HeaderMap::new();for raw in v["headers"].as_array().unwrap(){add(&mut h,"cookie",raw)}
 cookie_from_headers(&h).map(|s|json!({"hash":hash(&s),"length":s.len()})).unwrap_or(Value::Null)},
 "token"=>{let t=token();let b=URL_SAFE_NO_PAD.decode(&t).unwrap();json!(t.len()==43&&b.len()==32&&(0..32).step_by(16).all(|i|b[i+6]&0xf0==0x40&&b[i+8]&0xc0==0x80))},
 "fence"=>fence(v),_=>Value::Null}
}
fn main(){for line in io::stdin().lock().lines(){let line=line.unwrap();let v:Value=serde_json::from_str(&line).unwrap();println!("{}",run(&v));}}
'''

def cases():
    ids=["00000000-0000-0000-0000-000000000001","ABCDEF01-2345-6789-ABCD-0123456789AB"]
    uid=ids[0];out=[]
    def add(op,**kwargs):out.append((dict(op=op,**kwargs),False))
    def diff(op,**kwargs):out.append((dict(op=op,**kwargs),True))
    for string in ("","a","\\u00a0","\t unicode 测试 \u3000","x\x00y"):
        add("hash",raw=string);add("fingerprint",raw=string)
    for headers in ([],["unused=abc"],["videoroll_admin_device="],["a=1; videoroll_admin_device= x "],
                    ["videoroll_admin_device =wrong","videoroll_admin_device=next"],
                    ["videoroll_admin_device=x=y;videoroll_admin_device=second"],
                    ["videoroll_admin_device=first","videoroll_admin_device=second"],
                    ["videoroll_admin_device=☃","videoroll_admin_device=valid"],
                    ["videoroll_admin_device="+"x"*2048,"videoroll_admin_device=z"],
                    ["videoroll_admin_device="+"x"*2047],
                    ["videoroll_admin_device=\t\tvalue\t "]):
        add("cookie",headers=headers)
    variants=ids+[uid.replace("-",""),"{"+uid+"}","urn:uuid:"+uid,"URN:UUID:"+uid,
                   "\u3000"+uid+"\t","bad","",uid+"\x00",uid.replace("-","",1),"{"+uid.replace("-","")+"}","x"*129]
    for id in variants:
        for kind in ("login"," PUBLISH\t","LoGiN","invalid",""):
            add("create",body=json.dumps({"desktop_type":kind,"resource_id":id}))
    for body in ("null","{}","[]",'["login","'+uid+'"]','["login","'+uid+'",3]',
                 '{"desktop_type":"login","desktop_type":"publish","resource_id":"'+uid+'"}',
                 '{"desktop_type":"login","resource_id":"'+uid+'","resource_id":"'+uid+'"}',
                 '{"desktop_type":null,"resource_id":"'+uid+'"}',
                 '{"desktop_type":"login","resource_id":1}',
                 '{"desktop_type":"login","resource_id":"'+uid+'","ignored":{"a":1,"a":2}}',
                 "x"*4097," " *4096):
        add("create",body=body)
    # Serde ignores unknown fields using a different recursion path; C
    # deliberately rejects overdeep entire request before generic parse.
    diff("create",body='{"desktop_type":"login","resource_id":"'+uid+'","ignored":'+"["*150+"0"+"]"*150+"}")
    for path in ("/social-login/vnc.html","/social-publish/websockify","/social-login/websockify/",
                 "/social-login//file","/social-login/","/social-login","/social-login/a/","/admin","//evil/social-login/file",
                 "https://evil/social-login/file","/social-login/%2e%2e/admin","/social-login/a/../file",
                 "/social-login/a/./file","/social-login/x#ignored","/social-login/file space",
                 "/social-login/file#fragment?grant=other"):
        add("scope",uri=path,grant="header",resource=uid)
    for query in ("","?grant=abc&resource="+uid,"?grant=&grant=second&resource="+uid,
                  "?grant=+&grant=second&resource="+uid,"?grant=first&grant=second&resource="+uid,
                  "?grant=foo+bar&resource="+uid,"?grant=abc&resource=bad","?resource="+uid+"&grant=%61",
                  "?grant=abc&resource="+uid+"#fragment","?grant=abc/../x&resource="+uid,
                  "?grant=abc&resource="+uid+"&unknown=1","?grant=abc&resource="+uid+"&resource=bad",
                  "?resource=&grant=abc", "?grant=x=y&resource="+uid):
        add("scope",uri="/social-login/websockify"+query,grant="fallback",resource=uid)
    for id in variants:add("scope",uri="/social-publish/vnc.html",grant="g",resource=id)
    for grant in (""," ", "a"*1024,"a"*1025,"\t token \t","abc\x00suffix","☃"):
        add("scope",uri="/social-login/websockify",grant=grant,resource=uid)
    # Security differences: WHATWG silently normalizes a final dot segment
    # before query and interior horizontal tabs. C refuses instead.
    diff("scope",uri="/social-login/a/.?grant=g&resource="+uid,grant="",resource="")
    diff("scope",uri="/social-login/a/b/..?grant=g&resource="+uid,grant="",resource="")
    diff("scope",uri="/social-login/a\t/websockify?grant=g&resource="+uid,grant="",resource="")
    for _ in range(32):add("token")
    owner="1"*64
    base={"desktop_type":"login","resource_id":uid,"session_fingerprint":owner,"reconnect_limit":8,"reconnect_count":0}
    def fence(scope,**other):
        params=dict(kind="login",id=uid,owner=owner,subject=owner,status="active",found=True,expired=False,consume=True,scope=json.dumps(scope))
        params.update(other);add("fence",**params)
    for key in ("desktop_type","resource_id","session_fingerprint","reconnect_limit","reconnect_count"):
        for value in (None,"bad",False,1.5,-1,0,8,12,13):
            f=dict(base);f[key]=value;fence(f)
        f=dict(base);del f[key];fence(f)
    for count in (-1,0,1,7,8,9,12,13):
        for limit in (-1,0,1,8,12,13):
            for consume in (False,True):fence(dict(base,reconnect_count=count,reconnect_limit=limit),consume=consume)
    for status in ("active","revoked","expired","consumed"):
        for expired in (True,False):
            for subject in (owner,"2"*64):fence(base,status=status,subject=subject,expired=expired)
    fence(base,found=False);fence([],consume=False)
    fence(dict(base,reconnect_count=-1),consume=False)
    return out

def main():
    allcases=cases()
    lines="".join(json.dumps(data,ensure_ascii=False)+"\n" for data,_ in allcases)
    with tempfile.TemporaryDirectory(prefix="vr-desktop-rust-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"src/main.rs").write_text(oracle_source())
        (root/"Cargo.toml").write_text('''[package]
name="desktop-policy-oracle"
version="0.1.0"
edition="2024"
[dependencies]
base64="=0.22.1"
http="=1.5.0"
serde={version="=1.0.229",features=["derive"]}
serde_json="=1.0.154"
sha2="=0.10.9"
subtle="=2.6.1"
url="=2.5.9"
uuid={version="=1.29.3",features=["v4"]}
hex="=0.4.3"
''')
        env=dict(os.environ,CARGO_TARGET_DIR=str(root/"target"),CARGO_NET_OFFLINE="true")
        subprocess.run(["cargo","build","--offline","-j1","--quiet"],cwd=root,env=env,check=True)
        def run(binary):
            output=subprocess.check_output([str(binary)],input=lines,text=True)
            return [json.loads(line) for line in output.splitlines()]
        a=run(root/"target/debug/desktop-policy-oracle");b=run(DRIVER)
        assert len(a)==len(b)==len(allcases)
        exact=0;safe=0
        for (case,allowed),x,y in zip(allcases,a,b):
            if x==y:exact+=1;continue
            assert allowed and x.get("result")=="ok" and y.get("result") in ("path_forbidden","invalid_payload"),(case,x,y)
            safe+=1
        assert safe>=3,safe
        print(f"PASS actual extracted Rust pure scope/creation/hash/cookie/token/fence oracle: {exact} exact, {safe} explicit safe fail-closed differences; no network/DB")
if __name__=="__main__":main()
