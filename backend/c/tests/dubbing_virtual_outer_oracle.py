#!/usr/bin/env python3
"""Original non-Echo outer source receipt, virtual fixed markers only."""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
MAX=(1<<63)-1


def fragment(text,a,b):
    at=text.index(a)
    return text[at:text.index(b,at)]


def replace_once(s,a,b):
    assert s.count(a)==1,a
    return s.replace(a,b)


def original_source():
    src=(ROOT/"rust/src/youdub_control_v1.rs").read_text()
    native=src[src.index("async fn configure_native("):]
    # This exact condition follows the closing Echo branch in original.
    code=fragment(native,"    if body.model.is_some() {\n        return Err(AppError::Invalid(","\n}\n#[derive(Debug, Deserialize)]")
    setup=fragment(code,"    let runtime = runtime_path(&state);","    let original = control_config(&runtime);")
    code=replace_once(code,setup,"    virtual_lock(v,s)?;\n")
    code=replace_once(code,"    let original = control_config(&runtime);","    let original = marker_config(v);")
    provider=fragment(code,'    let provider = original["tts_provider"]',"    if body.enabled && !provider_ready")
    code=replace_once(code,provider,'    let provider="fixture-provider";\n    let provider_ready=flag(v,16);\n    s.requested=Some(requested_resident);\n')
    code=replace_once(code,"active_jobs(&state).await?","virtual_active(v,s)?")
    code=replace_once(code,"start_resident(&state, &runtime, Some(provider)).await?","virtual_start(v,s)?")
    stop=fragment(code,"        let source = bridge_path(&state);","    }\n    if let Err(e)")
    code=replace_once(code,stop,"        virtual_stop(v,s)?;\n")
    code=replace_once(code,"write_control(&runtime, body.enabled, requested_resident)","write_marker(v,s,body.enabled,requested_resident)")
    compensate=fragment(code,"            let source = bridge_path(&state);","        }\n        return Err(e);")
    code=replace_once(code,compensate,"            let _=virtual_compensate(v,s);\n")
    code=replace_once(code,"    drop(guard);","    s.attempts|=64;")
    code=replace_once(code,"Ok(Json(status(&state).await?))","Ok(virtual_status(v,s)?)")

    write=fragment(src,"fn write_control(runtime: &Path,","fn persist_control(")
    write=replace_once(write,"fn write_control(runtime: &Path,","fn write_marker(v:&[u64],s:&mut Ledger,")
    write=replace_once(write,"control_config(runtime)","marker_config(v)")
    write=replace_once(write,"persist_control(runtime, &config)","virtual_persist(v,s,&config)")
    active=fragment(src,"    Ok(from_python.saturating_add(from_rust))","\n}\nconst ECHO_UNIT")
    active=replace_once(active,"    Ok(from_python.saturating_add(from_rust))",
        "    let count=from_python.saturating_add(from_rust);\n    s.active_count=Some(count);\n    Ok(count)")
    error=(ROOT/"rust/src/error.rs").read_text()
    for exact in ('#[error("invalid input: {0}")]', '#[error("conflict: {0}")]',
                  'StatusCode::BAD_GATEWAY => "upstream temporarily unavailable".to_string(),',
                  'StatusCode::INTERNAL_SERVER_ERROR => "internal server error".to_string(),'):
        assert exact in error
    assert 'YouDub runtime is not a normal directory' in src
    return r"""
use serde_json::{Value,json};
type AppResult<T>=Result<T,AppError>;
enum AppError{Invalid(String),Conflict(String),Io,Unavailable}
struct EngineControl{enabled:bool,resident:Option<bool>,model:Option<String>}
#[derive(Default)] struct Ledger{attempts:u32,requested:Option<bool>,active_count:Option<i64>,persisted:Option<Value>}
fn flag(v:&[u64],mask:u64)->bool{v[0]&mask!=0}
fn marker_config(v:&[u64])->Value{
    if !flag(v,8){return json!(false);}
    let mut value=json!({"fixture_preserved":"fixture-marker"});
    match v[2]{0=>{},1=>value["resident"]=json!(false),2=>value["resident"]=json!(true),
        3=>value["resident"]=json!("fictional-nonbool"),_=>unreachable!()}
    value
}
fn virtual_lock(v:&[u64],s:&mut Ledger)->AppResult<()>{
    s.attempts|=1;
    match v[3]{0=>Ok(()),1=>Err(AppError::Io),2=>Err(AppError::Unavailable),
        3=>Err(AppError::Conflict("YouDub runtime is not a normal directory".into())),_=>unreachable!()}
}
fn virtual_active(v:&[u64],s:&mut Ledger)->AppResult<i64>{
    s.attempts|=2;
    if !flag(v,32){return Err(AppError::Io);}
    let from_python=v[5] as i64;
    let from_rust=v[6] as i64;
""" +active+r"""
}
fn virtual_start(v:&[u64],s:&mut Ledger)->AppResult<bool>{
    s.attempts|=4;
    match v[4]{0=>Err(AppError::Io),1=>Ok(false),2=>Ok(true),_=>unreachable!()}
}
fn virtual_stop(v:&[u64],s:&mut Ledger)->AppResult<()>{
    s.attempts|=8;
    if flag(v,64){Ok(())}else{Err(AppError::Io)}
}
fn virtual_compensate(v:&[u64],s:&mut Ledger)->AppResult<()>{
    s.attempts|=32;
    if flag(v,256){Ok(())}else{Err(AppError::Io)}
}
fn virtual_persist(v:&[u64],s:&mut Ledger,marker:&Value)->AppResult<()>{
    s.attempts|=16;
    if flag(v,128){s.persisted=Some(marker.clone());Ok(())}else{Err(AppError::Io)}
}
fn virtual_status(v:&[u64],s:&mut Ledger)->AppResult<Value>{
    s.attempts|=128;
    if flag(v,512){Ok(json!({"fixture_status":"fixture-returned"}))}else{Err(AppError::Io)}
}
""" +write+r"""
fn process(v:&[u64],s:&mut Ledger)->AppResult<Value>{
    let body=EngineControl{enabled:flag(v,1),resident:match v[1]{0=>None,1=>Some(false),2=>Some(true),_=>unreachable!()},
        model:if flag(v,4){Some("fixture-model-marker".into())}else{None}};
""" +code+r"""
}
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let v:Vec<u64>=serde_json::from_str(&line.unwrap()).unwrap();
        let mut s=Ledger::default();
        let (status,body)=match process(&v,&mut s){
            Ok(body)=>(200,body),
            Err(e)=>{
                let (status,detail)=match e{
                    AppError::Invalid(x)=>(400,format!("invalid input: {x}")),
                    AppError::Conflict(x)=>(409,format!("conflict: {x}")),
                    AppError::Io=>(500,"internal server error".into()),
                    AppError::Unavailable=>(502,"upstream temporarily unavailable".into())
                };
                (status,json!({"detail":detail}))
            }
        };
        println!("{}",json!({"attempts":s.attempts,"requested_resident":s.requested,"active_count":s.active_count,
            "persisted_marker":s.persisted,"status":status,"body":body}));
    }
}
"""


def batch(binary,cases):
    data="".join(json.dumps(x)+"\n" for x in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    # All early request/marker state and lock precedence, restart ignored.
    cases=[[low| (32|64|128|256|512),req,old,lock,2,0,0]
           for low,req,old,lock in itertools.product(range(32),range(3),range(4),range(4))]
    # Full late-operation outcome flags (ready, count, stop, write,
    # compensation, status), start status and active count choices.
    cases += [[base|(later<<4),req,old,0,start,a,b]
              for base,later,req,old,start,(a,b) in itertools.product(
                  (0,1,8,9),range(64),range(3),(0,2),range(3),((0,0),(1,0),(0,1),(MAX,MAX)))]
    holds=[[1024,0,0,0,2,0,0],[1023,3,0,0,2,0,0],[1023,0,4,0,2,0,0],
           [1023,0,0,4,2,0,0],[1023,0,0,0,3,0,0],[1023,0,0,0,2,MAX+1,0]]
    with tempfile.TemporaryDirectory(prefix="vr-dubbing-virtual-outer-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle"
        src.write_text(original_source())
        errors=[]
        for lib in sorted(deps.glob("libserde_json-*.rlib")):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                "--extern",f"serde_json={lib}","-o",str(rust)],capture_output=True,timeout=60)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-1600:])
        else:raise RuntimeError("cached original source oracle unavailable: "+repr(errors))
        success=0
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            if actual["status"]==200:success+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {len(cases)} exact virtual non-Echo outer receipts ({success} success markers), "
              f"{len(holds)} conservative holds; no actual operations")


if __name__=="__main__":
    main()
