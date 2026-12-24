#!/usr/bin/env python3
"""Fixed marker lists vs actual original option and validation fragments."""
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
N=36


def fragment(text,a,b):
    start=text.index(a)
    return text[start:text.index(b,start)]


def replace_once(text,a,b):
    assert text.count(a)==1,a
    return text.replace(a,b)


def oracle_source():
    src=(ROOT/"rust/src/subtitle_asr_test_v1.rs").read_text()
    checks=fragment(src,"fn valid_numeric(","async fn asr_stored(")
    option=fragment(src,"fn asr_option(","async fn post_audio(")
    form=fragment(src,"    let mut form = multipart::Form::new()","    let mut request = client()?.post(url.clone())")
    form=replace_once(form,"multipart::Form::new()","Collector::new()")
    form=replace_once(form,'\n        .part("file", file)',"")
    minimal=fragment(src,"        let minimal = multipart::Form::new()","        let mut request = client()?.post(url).multipart(minimal)")
    minimal=replace_once(minimal,"multipart::Form::new()","Collector::new()")
    minimal=replace_once(minimal,'\n            .part("file", file)',"")
    body=src[src.index("async fn external_test("):]
    validate=fragment(body,"    for (k, a, b) in [","    let started = Instant::now();")
    error=(ROOT/"rust/src/error.rs").read_text()
    invalid=re.search(r'#\[error\("([^"]+)"\)\]\n    Invalid\(String\)',error).group(1)
    return r"""
use serde_json::{Value,json,Map};
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
impl std::fmt::Display for AppError{
    fn fmt(&self,f:&mut std::fmt::Formatter<'_>)->std::fmt::Result{
        match self{AppError::Invalid(x)=>write!(f,""" + json.dumps(invalid) + r""",x)}
    }
}
""" + checks + option + r"""
const MARKERS:[&str;36]=["","null","false","true","0","0.0","-0.0","1","1.0",
    "32","50","400","2000","5000","0.1","0.5","0.95","1.5","10","500","30","33",
    "0.05","1.01","49","5001","2001","31","9","501","\"\"","\" fixture marker \"","{}","[]","-1","-1.0"];
const KEYS:[&str;8]=["batch_size","vad_enabled","vad_threshold","min_silence_ms","speech_pad_ms",
    "condition_on_previous_text","max_segment_seconds","max_segment_chars"];
const STORED:[&str;6]=["external_whisper_batch_size","external_whisper_vad_enabled","external_whisper_vad_threshold",
    "external_whisper_min_silence_ms","external_whisper_speech_pad_ms","external_whisper_condition_on_previous_text"];
fn marker_map(ids:&[usize],keys:&[&str])->Value{
    let mut values=Map::new();
    for (&id,&key) in ids.iter().zip(keys){
        if id!=0{values.insert(key.into(),serde_json::from_str(MARKERS[id]).unwrap());}
    }
    Value::Object(values)
}
struct Collector(Vec<(String,String)>);
impl Collector{
    fn new()->Self{Self(Vec::new())}
    fn text(mut self,key:impl Into<String>,v:impl Into<String>)->Self{
        self.0.push((key.into(),v.into()));self
    }
}
fn check(body:&Value)->AppResult<()>{
""" +validate+ r"""
    Ok(())
}
fn project(external_config:Option<(&Value,&Value)>)->Vec<(String,String)>{
    let model="fixture-model";
""" +form+ r"""
    form.0
}
fn minimal()->Vec<(String,String)>{
    let model="fixture-model";
""" +minimal+ r"""
    minimal.0
}
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let (mode,supplied,stored):(u8,Vec<usize>,Vec<usize>)=serde_json::from_str(&line.unwrap()).unwrap();
        let body=marker_map(&supplied,&KEYS);
        let settings=marker_map(&stored,&STORED);
        let value=match mode{
            0=>match check(&body){
                Err(e)=>json!({"scope":"typed_invalid","error":e.to_string()}),
                Ok(())=>json!({"scope":"typed_diagnostic","options":project(Some((&body,&settings)))})
            },
            1=>json!({"scope":"helper_diagnostic","options":project(Some((&body,&settings)))}),
            2=>json!({"scope":"nonexternal_diagnostic","options":project(None)}),
            3=>json!({"scope":"minimal_diagnostic","options":minimal()}),
            _=>unreachable!()
        };
        println!("{value}");
    }
}
"""


def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    base=[7,3,15,12,11,3]
    empty=[0]*8
    helper=[]
    typed=[]
    # Source helper-level arbitrary scalar/object/array precedence, explicitly
    # not a claim that malformed request types reach the external API.
    for field,a,b in itertools.product(range(6),range(N),range(N)):
        supplied=empty.copy()
        stored=[0]*6
        supplied[field]=a
        stored[field]=b
        helper.append([1,supplied,stored])
    for field,value in itertools.product(range(8),range(N)):
        supplied=empty.copy()
        supplied[field]=value
        typed.append([0,supplied,base.copy()])
    # Multiple invalid fields, exact Rust validation order.
    for i,j in itertools.combinations(range(8),2):
        for a,b in itertools.product((2,30,32,34),(2,30,32,34)):
            supplied=empty.copy()
            supplied[i],supplied[j]=a,b
            typed.append([0,supplied,base.copy()])
    choices=[(7,9),(2,3),(14,16),(10,13),(4,12),(2,3)]
    for stored in itertools.product(*choices):
        for pattern in (0,1):
            supplied=empty.copy()
            supplied[:6]=[pattern]*6
            typed.append([0,supplied,list(stored)])
    # Mixed independent values; integral float, explicit false, zero and
    # negative-zero retained; accepted maxseg inputs never forwarded.
    typed += [[0,[8,2,16,10,6,2,20,19],base.copy()],
              [0,[17,2,14,11,5,2,17,17],base.copy()],
              [0,[9,3,15,13,12,3,7,18],base.copy()]]
    modes=[[mode,[a]*8,[b]*6] for mode,a,b in itertools.product((2,3),range(N),range(N))]
    cases=helper+typed+modes
    holds=[[0,empty,[0]*6],[0,empty,[8,3,15,12,11,3]],
           [0,empty,[7,3,7,12,11,3]],[0,empty,[7,30,15,12,11,3]],
           [4,empty,base.copy()],[1,[N]*8,base.copy()],[1,empty,[N]*6]]
    with tempfile.TemporaryDirectory(prefix="vr-asr-option-diagnostic-") as temp:
        src=Path(temp)/"oracle.rs"; rust=Path(temp)/"oracle"
        src.write_text(oracle_source())
        errors=[]
        for lib in sorted(deps.glob("libserde_json-*.rlib")):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                              "--extern",f"serde_json={lib}","-o",str(rust)],capture_output=True,timeout=60)
            if p.returncode==0:
                break
            errors.append(p.stderr.decode(errors="replace")[-1600:])
        else:
            raise RuntimeError("cached Rust oracle unavailable: "+repr(errors))
        scopes={}
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            scopes[actual["scope"]]=scopes.get(actual["scope"],0)+1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        assert set(scopes)=={"typed_invalid","typed_diagnostic","helper_diagnostic","nonexternal_diagnostic","minimal_diagnostic"}
        print(f"PASS {len(cases)} exact original option diagnostics/typed validations {scopes}; "
              f"{len(holds)} conservative envelope holds; fixed fictional markers only")


if __name__=="__main__":
    main()
