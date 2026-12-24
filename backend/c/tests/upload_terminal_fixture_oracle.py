#!/usr/bin/env python3
"""Source-derived virtual upload receipt only; no actual ZIP/file/thread operations."""
import importlib.util
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
MAX_WIRE=20*1024**3
MAX_SIZE=40*1024**3
MAX64=(1<<64)-1


def replace_once(text,a,b):
    assert text.count(a)==1,a
    return text.replace(a,b)


def fragment(text,a,b):
    at=text.index(a)
    return text[at:text.index(b,at)]


def original_source():
    # Reuse exact prior source extraction and marker stubs, not a second
    # hand-written admission/wire algorithm. Existing oracle main is excluded.
    p=ROOT/"backend/c/tests/whisper_upload_wire_differential.py"
    spec=importlib.util.spec_from_file_location("wire_source_fragments",p)
    wire=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(wire)
    base=wire.ORACLE[:wire.ORACLE.index("fn main(){")]
    base=replace_once(base,"enum AppError{Invalid(String),Conflict(String),TooLarge(String),Io}",
                      "enum AppError{Invalid(String),Conflict(String),TooLarge(String),Io,Unavailable(String)}")
    base=replace_once(base,"fn process(v:&Value,ledger:&mut Ledger)->Result<(),AppError>",
                      "fn process(v:&Value,ledger:&mut Ledger,terminal:&mut u32)->Result<Value,AppError>")
    base=replace_once(base," ledger.attempts|=4;io(v,\"temp_open_ok\")?;let mut file=VirtualFile{v,ledger};",
                      " let result=(||->Result<Value,AppError>{\n ledger.attempts|=4;io(v,\"temp_open_ok\")?;let mut file=VirtualFile{v,ledger};")
    assert base.endswith(" Ok(())}\n")
    base=base[:-len(" Ok(())}\n")]
    src=(ROOT/"rust/src/subtitle_model_upload_v1.rs").read_text()
    tail=fragment(src,"        let data = tokio::task::spawn_blocking({","\n}\npub fn router()")
    prefix=fragment(tail,"tokio::task::spawn_blocking({","move || -> AppResult<Value> {")
    tail=replace_once(tail,prefix+"move || -> AppResult<Value> {","virtual_join(v,terminal,|| -> Result<Value,AppError> {")
    tail=replace_once(tail,"crate::subtitle_model_zip_v1::extract(&temporary, &dest)?;","virtual_extract(v)?;")
    tail=replace_once(tail,"dest.to_string_lossy()","\"fixture-destination\"")
    tail=replace_once(tail,"subtitle_models_v1::dir_bytes(&dest)","v[\"size\"].as_u64().unwrap()")
    tail=replace_once(tail,"            }\n        })\n        .await","            })")
    tail=replace_once(tail,"Ok(Json(data))","Ok(data)")
    tail=replace_once(tail,"    }\n    .await;","    })();")
    tail=replace_once(tail,"fs::remove_file(&temporary).await","virtual_cleanup(v,terminal)")
    zip_src=(ROOT/"rust/src/subtitle_model_zip_v1.rs").read_text()
    bounds=fragment(zip_src,"const MAX_FILES:", "fn member_path(")
    # Exact original representative error expressions, no ZIP or path
    # operations. Use the full source expressions with their static bounds.
    exists=fragment(zip_src,"return Err(AppError::Invalid(\n            \"model already exists; delete it first\"",";\n")
    symlink=fragment(zip_src,'return Err(AppError::Invalid("zip contains symbolic link"',';\n')
    entries=fragment(zip_src,'return Err(AppError::TooLarge(format!(\n            "zip contains too many entries',';\n')
    declared=fragment(zip_src,'return Err(AppError::TooLarge(format!(\n                    "zip uncompressed size too large (max',';\n')
    actual=fragment(zip_src,'return Err(AppError::TooLarge("zip uncompressed size too large"',';\n')
    funcs=r"""
fn virtual_extract(v:&Value)->Result<(),AppError>{
    match v["extract"].as_u64().unwrap(){
        0=>Ok(()),
        1=>{EXISTS;},
        2=>{SYMLINK;},
        3=>{ENTRIES;},
        4=>{DECLARED;},
        5=>{ACTUAL;},
        6=>Err(AppError::Io),
        _=>unreachable!()
    }
}
fn virtual_join<F:FnOnce()->Result<Value,AppError>>(v:&Value,terminal:&mut u32,f:F)->Result<Result<Value,AppError>,()>{
    *terminal|=1;
    if v["extract"]==json!(7){Err(())}else{Ok(f())}
}
fn virtual_cleanup(v:&Value,terminal:&mut u32)->Result<(),()>{
    *terminal|=2;
    if v["cleanup_ok"]==json!(true){Ok(())}else{Err(())}
}
"""
    for a,b in [("EXISTS",exists),("SYMLINK",symlink),("ENTRIES",entries),("DECLARED",declared),("ACTUAL",actual)]:
        funcs=replace_once(funcs,a,b)
    errors=(ROOT/"rust/src/error.rs").read_text()
    for exact in ("Self::Upstream(_) | Self::Unavailable(_) => StatusCode::BAD_GATEWAY,",
                  'StatusCode::BAD_GATEWAY => "upstream temporarily unavailable".to_string(),',
                  'StatusCode::INTERNAL_SERVER_ERROR => "internal server error".to_string(),'):
        assert exact in errors
    return base+"drop(file);\n"+tail+"\n}\n"+bounds+funcs+r"""
fn public(e:&AppError)->(u32,String){
    match e{
        AppError::Invalid(s)=>(400,format!("invalid input: {s}")),
        AppError::Conflict(s)=>(409,format!("conflict: {s}")),
        AppError::TooLarge(s)=>(413,format!("payload too large: {s}")),
        AppError::Io=>(500,"internal server error".into()),
        AppError::Unavailable(_)=>(502,"upstream temporarily unavailable".into())
    }
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        let mut l=Ledger::default();let mut terminal=0;
        let r=process(&v,&mut l,&mut terminal);
        let (status,body)=match &r{
            Ok(body)=>(200,body.clone()),
            Err(e)=>{let (s,d)=public(e);(s,json!({"detail":d}))}
        };
        let ready=terminal&1!=0;
        let wire_status=if ready{0}else{status};
        let wire_detail=if ready{"ready for extraction (fixture only)".to_owned()}else{body["detail"].as_str().unwrap().to_owned()};
        println!("{}",json!({"wire":{"ready":ready,"status":wire_status,"detail":wire_detail,
            "name":l.name,"completed_bytes":l.completed_bytes,"completed_writes":l.completed_writes,"attempts":l.attempts},
            "terminal_attempts":terminal,"status":status,"body":body}));
    }
}
"""


def chunk(size,write_ok=True,malformed=False):
    return dict(size=size,write_ok=write_ok,malformed=malformed)


def mapped(case):
    scenario,extraction,size,cleanup=case
    row=dict(name=" fixture-model ",gate="true",first=2,field_name="file",filename="fixture.zip",
             root_ok=True,dest_probe_ok=True,dest_exists=False,temp_open_ok=True,
             chunks=[chunk(3),chunk(4)],flush_ok=True,sync_ok=True,
             extract=extraction,size=size,cleanup_ok=cleanup)
    changes=[{},{"name":" "},{"gate":"false"},{"first":0},{"first":1},
             {"field_name":"fixture-field"},{"filename":"fixture.other"},{"root_ok":False},
             {"dest_probe_ok":False},{"dest_exists":True},{"temp_open_ok":False},
             {"chunks":[chunk(3),chunk(4,malformed=True)]},
             {"chunks":[chunk(MAX_WIRE),chunk(1)]},{"chunks":[chunk(3),chunk(MAX64)]},
             {"chunks":[chunk(3),chunk(4,write_ok=False)]},{"flush_ok":False},{"sync_ok":False},
             {"chunks":[]},{"chunks":[chunk(MAX_WIRE-1),chunk(1)]}]
    row.update(changes[scenario])
    return row


def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    cases=[list(x) for x in itertools.product(range(19),range(8),(0,1,MAX_SIZE), (False,True))]
    # Size markers ignored on wire/extraction failures, including join errors.
    cases += [[wire,extract,MAX64,cleanup] for wire,extract,cleanup in itertools.product(range(19),range(8),(False,True))
              if wire not in (0,17,18) or extract!=0]
    holds=[[wire,0,size,cleanup] for wire,size,cleanup in itertools.product((0,17,18),(MAX_SIZE+1,MAX64),(False,True))]
    holds += [[19,0,0,True],[0,8,0,True]]
    with tempfile.TemporaryDirectory(prefix="vr-upload-terminal-oracle-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle"
        src.write_text(original_source())
        errors=[]
        for lib in sorted(deps.glob("libserde_json-*.rlib")):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                              "--extern",f"serde_json={lib}","-o",str(rust)],capture_output=True,timeout=60)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-1600:])
        else:raise RuntimeError("cached Rust upload oracle unavailable: "+repr(errors))
        exact=successes=0
        for case,a,b in zip(cases,batch(rust,[mapped(c) for c in cases]),batch(binary,cases)):
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            exact+=1
            if actual["status"]==200:successes+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {exact} exact source upload terminal outcomes ({successes} success receipts), "
              f"{len(holds)} conservative holds; fixed fictional markers only")


if __name__=="__main__":
    main()
