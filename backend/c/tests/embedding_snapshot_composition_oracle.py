#!/usr/bin/env python3
"""Exact existing Rust source-derived stages composed with virtual outer markers."""
import importlib.util
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CAP=512*1024**3
MAX=(1<<64)-1


def load(name):
    p=ROOT/"backend/c/tests"/(name+".py")
    spec=importlib.util.spec_from_file_location(name,p)
    mod=importlib.util.module_from_spec(spec);spec.loader.exec_module(mod);return mod


def fragment(s,a,b):
    i=s.index(a)
    return s[i:s.index(b,i)]


def replace_once(s,a,b):
    assert s.count(a)==1,a
    return s.replace(a,b)


def original_source():
    tuple_mod=load("snapshot_request_tuple_differential")
    manifest_mod=load("embedding_manifest_fixture_differential")
    final_mod=load("model_finalize_virtual_differential")
    prefix=tuple_mod.ORACLE[:tuple_mod.ORACLE.index("fn main(){")]
    prefix=replace_once(prefix,"enum AppError{Invalid(String),Conflict(String)}",
        "enum AppError{Invalid(String),Conflict(String),TooLarge(String),Io,Unavailable(String),Virtual,Manifest}")
    # Actual source-derived manifest parser and exact size expressions;
    # typed manifest decoding/count limit occurs in outer stage, not stream.
    stream=fragment(manifest_mod.ORACLE,"fn run(m:&str","fn main(){")
    first=fragment(stream,"fn run(m:&str"," let chunks:Vec<Vec<u64>>")
    stream=replace_once(stream,first,"fn run(manifest:&Manifest,seq:&str)->AppResult<Value>{\n")
    state=fragment(final_mod.ORACLE,"struct State{","fn original(v:&Value")
    src=(ROOT/"rust/src/subtitle_model_download_v1.rs").read_text()
    pre=fragment(src,"    fs::create_dir_all(&root).await?;","    let raw: Option<Value>")
    pre=replace_once(pre,"    fs::create_dir_all(&root).await?;\n    let dest = root.join(&name);\n    let exists = fs::try_exists(&dest).await?;",
        '    *phases|=1; if !yes(v,"root_ok"){return Err(AppError::Io);}\n'
        '    *phases|=2; if !yes(v,"probe_ok"){return Err(AppError::Io);}\n'
        '    let exists=yes(v,"prior_exists");')
    pre=replace_once(pre,"!body.force",'!yes(v,"force")')
    manifest=fragment(src,"    let manifest: Manifest = manifest_response.json().await?;","    let staging = root.join(")
    manifest=replace_once(manifest,"manifest_response.json().await?",'serde_json::from_str(v["manifest"].as_str().unwrap()).map_err(|_|AppError::Manifest)?')
    manifest=replace_once(manifest,"manifest.siblings.len()", 'if yes(v,"too_many"){MAX_FILES+1}else{manifest.siblings.len()}')
    # The original needs parentheses around the virtual marker expression.
    manifest=replace_once(manifest,"if if yes", "if (if yes")
    manifest=replace_once(manifest,"else{manifest.siblings.len()} > MAX_FILES","else{manifest.siblings.len()}) > MAX_FILES")
    stage=fragment(src,"    fs::create_dir(&staging).await?;","    let result = async {")
    stage=replace_once(stage,"    fs::create_dir(&staging).await?;",
        '    *phases|=8; if !yes(v,"stage_ok"){return Err(AppError::Io);}')
    dto=fragment(src,"        Ok(Json(\n            json!({\"name\":name","    }\n    .await;\n    if result.is_err()")
    dto=replace_once(dto,"Ok(Json(","Ok(")
    dto=replace_once(dto,"dest.to_string_lossy()","\"fixture-destination\"")
    dto=replace_once(dto,"        ))","        )")
    # Source inspect fragment's synthetic state.inspect only proves that
    # receipt size marker is available; actual filesystem read never runs.
    source=prefix+"\nuse serde::Deserialize;\nuse std::collections::BTreeSet;\n"+manifest_mod.CAP+manifest_mod.TYPES+stream+state
    source+=r"""
fn snapshot(v:&Value,tuple:&Value,phases:&mut u32,state_slot:&mut Option<State>,ledger:&mut Option<Value>)->AppResult<Value>{
    let name=tuple["name"].as_str().unwrap();
""" + pre + r"""
    *phases|=4;
""" +manifest+stage+r"""
    *state_slot=Some(State{dest:if exists{1}else{0},backup:false,staging:true,attempts:0});
    let state=state_slot.as_mut().unwrap();
    let result=(||->AppResult<Value>{
       *phases|=16;
       *ledger=Some(run(&manifest,v["chunks"].as_str().unwrap())?);
       *phases|=32;
""" +final_mod.FINAL+final_mod.INSPECT+r"""
       let actual=v["size"].as_u64().unwrap();
""" +dto+r"""
    })();
""" +final_mod.CLEAN+r"""
}
fn public(e:&AppError)->(u32,String){
    match e{
        AppError::Invalid(s)=>(400,format!("invalid input: {s}")),
        AppError::Conflict(s)=>(409,format!("conflict: {s}")),
        AppError::TooLarge(s)=>(413,format!("payload too large: {s}")),
        AppError::Io|AppError::Virtual=>(500,"internal server error".into()),
        AppError::Unavailable(_)|AppError::Manifest=>(502,"upstream temporarily unavailable".into())
    }
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        let mut phases=0;let mut state:Option<State>=None;let mut ledger:Option<Value>=None;
        let (tuple,result)=match original(&v){
            Ok(t)=>{let r=snapshot(&v,&t,&mut phases,&mut state,&mut ledger);(t,r)},
            Err(e)=>{let (s,d)=public(&e);(json!({"ready":false,"status":s,"detail":d}),Err(e))}
        };
        let (status,body)=match result{Ok(body)=>(200,body),Err(e)=>{let(s,d)=public(&e);(s,json!({"detail":d}))}};
        let state=state.map(|s|json!({"dest":s.dest,"backup":s.backup,"staging":s.staging,"attempts":s.attempts}));
        println!("{}",json!({"tuple":tuple,"phases":phases,"state":state,"ledger":ledger,"status":status,"body":body}));
    }
}
"""
    return source


def mapped(case):
    request,manifest,flags,size=case
    opts=[{},{"name":" fixture/name "},{"gate":"false"},{"name":".."},{"revision":".."},
          {"model":""},{"model":"fixture//repository"}]
    row=dict(embedding_wrapper=True,prior_wrapper_qualified=True,gate="true",model="fixture/repository",
             name=None,revision=None,size=size,too_many=manifest==4)
    row.update(opts[request])
    keys=("root_ok","probe_ok","prior_exists","force","prior_manifest_qualified","stage_ok",
          "backup_move_ok","stage_move_ok","restore_ok","backup_cleanup_ok","inspect_ok","stage_cleanup_ok")
    row.update({k:bool(flags&(1<<i)) for i,k in enumerate(keys)})
    manifests=[
        ([],[]),
        ([{"rfilename":"fixture/a"},{"rfilename":"fixture/b","size":2}],[[1,2],[3]]),
        ([{"rfilename":"fixture-a"},{"rfilename":"fixture-b"}],[[CAP-1],[1]]),
        (None,[]),
        ([],[]),
        ([{"rfilename":".."}],[[]]),
        ([{"rfilename":"fixture-a","size":CAP+1}],[[]]),
        ([{"rfilename":"fixture-a"}],[[CAP+1]]),
        ([{"rfilename":"fixture-a"},{"rfilename":"fixture-b"}],[[1],[MAX]]),
        ([{"rfilename":"fixture-a"},{"rfilename":"fixture-a"}],[[1],[2]])]
    rows,chunks=manifests[manifest]
    row["manifest"]=json.dumps({"siblings":rows})
    row["chunks"]=json.dumps(chunks)
    return row


def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    # Root and stage precedence, full finalization flag product, typed
    # manifest failure before stage vs stream failure afterwards.
    fresh=4095&~4
    overwrite=4095
    cases=[[request,manifest,flags,size] for request,manifest,flags,size in itertools.product(
        range(7),range(10),(fresh,overwrite,overwrite&~8,fresh&~1,fresh&~2,fresh&~32),(0,CAP))]
    cases += [[req,m,early|late,1] for req,m,early,late in itertools.product(
        (0,1),range(10),(59,63),[n<<6 for n in range(64)])]
    holds=[[7,0,fresh,0],[0,0,fresh&~16,0],[0,0,fresh,CAP+1],[0,0,overwrite,MAX],[0,10,fresh,0]]
    # Unqualified size/manifest premise later than an already terminal error.
    cases += [[0,0,fresh&~1,MAX],[0,0,overwrite&~8,MAX],[0,3,fresh,MAX],[0,0,fresh&~1024,MAX]]
    with tempfile.TemporaryDirectory(prefix="vr-embedding-snapshot-composition-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle"
        src.write_text(original_source())
        errors=[]
        for serde_json,serde in itertools.product(sorted(deps.glob("libserde_json-*.rlib")),sorted(deps.glob("libserde-*.rlib"))):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                "--extern",f"serde_json={serde_json}","--extern",f"serde={serde}","-o",str(rust)],
                capture_output=True,timeout=60)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-2000:])
        else:raise RuntimeError("cached source oracle unavailable: "+repr(errors))
        success=0
        for case,a,b in zip(cases,batch(rust,[mapped(x) for x in cases]),batch(binary,cases)):
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            if actual["status"]==200:success+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {len(cases)} exact virtual snapshot compositions ({success} success marker receipts), "
              f"{len(holds)} conservative holds; no actual operations")


if __name__=="__main__":
    main()
