#!/usr/bin/env python3
"""Local embedding test post-load branch: original source and existing C
vector decoder with synthetic returned Values. No config/DB/credential,
endpoint, path/model/runtime, filesystem/host, network or live receipt.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_local_embedding_receipt_test"
SRC=(REPO/"rust/src/subtitle_remaining_v1.rs").read_text()
INFER=(REPO/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
a=SRC.index("    let text = body.text.trim();",SRC.index("async fn embedding_test(")); b=SRC.index("fn env(",a)
HANDLER=SRC[a:b].replace("let mut settings = crate::subtitle_embedding_infer_v1::load(&state).await?;","assert!(v[\"load_qualified\"]==json!(true)); let mut settings=loaded;")
a=HANDLER.index("    if let Some(key) = body.api_key"); b=HANDLER.index("    if let Some(timeout)",a)
HANDLER=HANDLER[:a]+'''    assert!(v["key_present"]==json!(false) && v["base_present"]==json!(false));
'''+HANDLER[b:]
HANDLER=HANDLER.replace("crate::subtitle_embedding_infer_v1::embed(&settings, text).await?",'embed_local(&settings,text,v)?').replace("Ok(Json(json!({","Ok(json!({").replace("})))","}))")
a=INFER.index('        if !matches!(settings.device.to_ascii_lowercase()',INFER.index('pub async fn embed('));b=INFER.index('        // The admin-selected directory',a)
DEVICE=INFER[a:b]
a=INFER.index('        let vector = value["embedding"]',b);b=INFER.index('        return Ok(vector);',a)+len('        return Ok(vector);')
VECTOR=INFER[a:b]
ORACLE='''use serde_json::{Value,json};use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Invalid(String),Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
struct Settings{provider:String,model:String,device:String,model_dir:String,dimensions:usize,timeout_seconds:f64}
struct Body{text:String,provider:Option<String>,model:Option<String>,device:Option<String>,model_dir:Option<String>,timeout_seconds:Option<f64>,dimensions:Option<usize>}
fn st(v:&Value,k:&str)->String{v[k].as_str().unwrap().to_owned()}
fn op(v:&Value,k:&str)->Option<String>{v[k].as_str().map(str::to_owned)}
fn embed_local(settings:&Settings,text:&str,v:&Value)->AppResult<Vec<f32>>{
 assert_eq!(settings.provider,"local");
'''+DEVICE+'''    assert!(v["prior_local_qualified"]==json!(true));let value=v["returned"].clone();
'''+VECTOR+'''
}
fn run(v:&Value)->AppResult<Value>{
 let loaded=Settings{provider:st(v,"provider"),model:st(v,"model"),device:st(v,"device"),model_dir:"synthetic directory".into(),dimensions:v["dims"].as_u64().unwrap() as usize,timeout_seconds:v["timeout"].as_f64().unwrap()};
 let body=Body{text:st(v,"text"),provider:op(v,"override_provider"),model:op(v,"override_model"),device:op(v,"override_device"),model_dir:if v["model_dir_present"]==json!(true){Some("synthetic alternate directory".into())}else{None},timeout_seconds:v["override_timeout"].as_f64(),dimensions:v["override_dims"].as_u64().map(|x|x as usize)};
'''+HANDLER+'''
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();let out=match run(&v){Ok(body)=>json!({"status":200,"body":body}),Err(AppError::Invalid(s))=>json!({"status":400,"detail":format!("invalid input: {s}")}),Err(AppError::Unavailable(s))=>{drop(s);json!({"status":502,"detail":"upstream temporarily unavailable"})}};println!("{}",out);}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","std::env","local_inference::","endpoint(","providers::","sqlx"))

BASE=dict(load_qualified=True,provider="local",model="synthetic-model",device="openvino:CPU",timeout=60,dims=2,text="hello",override_provider=None,override_model=None,override_device=None,key_present=False,base_present=False,model_dir_present=False,override_timeout=None,override_dims=None,prior_local_qualified=True,returned={"embedding":[1,0]})

def cases():
    yield BASE
    for text in ("","\u0085\u2003\n","x"*2000,"x"*2001,"中"*2000,"中"*2001,"\u200b"," \u3000 hello\u202f"):
        yield dict(BASE,text=text)
    for provider in ("local","LOCAL","\u0085 LoCaL\u3000"):
        yield dict(BASE,override_provider=provider)
    for model in ("","\u3000","m"*512,"m"*513,"中"*512,"中"*513," \u0085 synthetic model\u202f","a\u0000b"):
        yield dict(BASE,override_model=model)
    for timeout in (0,1,1.25,600,600.01):yield dict(BASE,override_timeout=timeout)
    for dims in (0,1,2,4096,4097,(1<<64)-1):
        yield dict(BASE,override_dims=dims,returned={"embedding":[1]*dims} if 1<=dims<=4096 else BASE["returned"])
    for device in ("openvino","OPENVINO:CPU","openvino:GPU","OpenVINO:GPU.0","openvino:gpu.1","openvino:gpu.2"," openvino","openvino:cpu ","CUDA","", "openvino\u0000"):
        yield dict(BASE,override_device=device)
    yield dict(BASE,model_dir_present=True)
    yield dict(BASE,override_model="",override_timeout=0,override_dims=0,override_device="bad")
    yield dict(BASE,override_timeout=0,override_dims=0,override_device="bad")
    yield dict(BASE,override_dims=0,override_device="bad")
    yield dict(BASE,override_device="bad",returned=None)
    for value in (None,{},[],1,"x",{"embedding":None},{"embedding":1},{"embedding":[]},
                  {"embedding":[1]}, {"embedding":[0,0]}, {"embedding":[0,-0.0]}, {"embedding":[1,2,3]},
                  {"embedding":[1,"2"]},{"embedding":[None,1]},{"embedding":[True,1]},{"embedding":[{},1]},
                  {"embedding":[0.125,-0.25]}, {"embedding":[16777216,-16777216]},{"embedding":[0,32768.0]},
                  {"embedding":[1,0],"extra":{"note":"synthetic"}}):
        yield dict(BASE,returned=value)
    yield dict(BASE,provider="local",model="loaded",device="OPENVINO:CPU",dims=1,returned={"embedding":[1]})


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-local-embedding-receipt-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
        assert any(r["status"]==200 for r in b) and any(r["status"]==502 for r in b)
    holds=[dict(BASE,load_qualified=False),dict(BASE,provider="openai"),dict(BASE,key_present=True),dict(BASE,base_present=True),dict(BASE,override_provider="openai"),dict(BASE,prior_local_qualified=False),dict(BASE,dims=0),dict(BASE,timeout=1),dict(BASE,returned={"embedding":[1,1e-40]}),dict(BASE,returned={"embedding":[1,0.1]}),dict(BASE,returned={"embedding":[1,16777217]}),dict(BASE,returned={"embedding":[1,1e39]}),dict(BASE,returned={"embedding":[0]*8193}),dict(BASE,returned={"embedding":[1,0],"extra":"x"*(1024*1024)})]
    assert run(C,holds)==[dict(status=0,detail="fixture hold")]*len(holds)
    ignored=[dict(BASE,text="",load_qualified=False,key_present=True),dict(BASE,override_model="",key_present=True),dict(BASE,override_timeout=0,prior_local_qualified=False),dict(BASE,override_device="bad",prior_local_qualified=False)]
    assert [r["status"] for r in run(C,ignored)]==[400]*len(ignored)
    print(f"PASS {len(rows)} exact original local embedding test result/error DTOs, {len(holds)} conservative holds, {len(ignored)} precedence specimens; no real inference or config")
if __name__=="__main__":main()
