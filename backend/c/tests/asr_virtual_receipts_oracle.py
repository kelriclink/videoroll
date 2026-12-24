#!/usr/bin/env python3
"""Fixed fictional ASR outcomes vs extracted original Rust response tails."""
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
MAX=(1<<64)-1


def fragment(text,a,b):
    start=text.index(a)
    return text[start:text.index(b,start)]


def replace_once(text,a,b):
    assert text.count(a)==1,a
    return text.replace(a,b)


def original_source():
    text=(ROOT/"rust/src/subtitle_asr_test_v1.rs").read_text()
    helpers=fragment(text,"fn normalized_text(","fn client()")
    whisper=fragment(text,"    let mut response = request.send().await?;","\nasync fn flac(")
    whisper=replace_once(whisper,"    let mut response = request.send().await?;","    let mut response = take(events,consumed)?;")
    whisper=replace_once(whisper,"external_config.is_some()","external")
    fallback=fragment(whisper,"        let file = multipart::Part::bytes(wav())","    }\n    let status")
    whisper=replace_once(whisper,fallback,"        response = take(events,consumed)?;\n")
    whisper=replace_once(whisper,"response.text().await","response.text()")
    whisper=replace_once(whisper,"        .json()\n        .await","        .json()")
    cf_start=text.index("async fn cloudflare_test(")
    cf=fragment(text[cf_start:],"        if !response.status().is_success()","\n    }\n    .await;")
    cf=replace_once(cf,"            .json()\n            .await","            .json()")
    wrappers=[]
    for name in ("external_test","groq_test","cloudflare_test"):
        body=text[text.index("async fn "+name+"("):]
        block=fragment(body,"    Ok(Json(match outcome {","\n}")
        block=replace_once(block,"    Ok(Json(match outcome {","    match outcome {")
        block=replace_once(block,"    }))","    }")
        assert block.count("started.elapsed().as_millis()")==2
        block=block.replace("started.elapsed().as_millis()","elapsed")
        block=replace_once(block,"        Err(e) => failure(","        Err(AppError::Hold) => return None,\n        Err(e) => failure(")
        wrappers.append("fn wrap_"+name+"(outcome:AppResult<Value>,elapsed:u128)->Option<Value>{\n    Some("+block+")\n}\n")
    err=(ROOT/"rust/src/error.rs").read_text()
    invalid=re.search(r'#\[error\("([^"]+)"\)\]\n    Invalid\(String\)',err).group(1)
    unavailable=re.search(r'#\[error\("([^"]+)"\)\]\n    Unavailable\(String\)',err).group(1)
    return r"""
use serde_json::{Value,json};
use http::StatusCode;
type AppResult<T>=Result<T,AppError>;
enum AppError{Invalid(String),Unavailable(String),Rendered,Hold}
impl std::fmt::Display for AppError{
    fn fmt(&self,f:&mut std::fmt::Formatter<'_>)->std::fmt::Result{
        match self{
""" + f'AppError::Invalid(x)=>write!(f,{json.dumps(invalid)},x),AppError::Unavailable(x)=>write!(f,{json.dumps(unavailable)},x),' + r"""
            AppError::Rendered=>f.write_str("fixture-rendered-error"),
            AppError::Hold=>unreachable!()
        }
    }
}
struct Receipt{status:StatusCode,body:u64}
impl Receipt{
    fn status(&self)->StatusCode{self.status}
    fn text(self)->Result<String,()>{
        match self.body{
            15=>Err(()),16=>Ok(String::new()),
            17|18|19=>{let mut s="界".repeat(499);if self.body>=18{s.push('😀');}if self.body==19{s.push('X');}Ok(s)},
            _=>unreachable!()
        }
    }
    fn json(self)->Result<Value,()>{
        serde_json::from_str(match self.body{
            1=>"{",2=>"null",
            3=>r#"{"segments":[{"start":0.5,"end":2.0,"text":" fixture  one "}]}"#,
            4=>"{}",5=>r#"{"words":[{"word":"fixture","start":0,"end":1},{"word":"two","start":1,"end":2}]}"#,
            6=>r#"{"text":" fixture  text "}"#,
            7=>r#"{"success":false}"#,8=>r#"{"success":false,"errors":null}"#,
            9=>r#"{"success":false,"errors":[{"message":"fixture"}]}"#,
            10=>r#"{"success":false,"errors":{"a":1,"z":"fixture"}}"#,
            11=>r#"{"success":false,"errors":"fixture"}"#,
            12=>r#"{"success":0,"result":{"text":"fixture nested"}}"#,
            13=>r#"{"success":"false","result":{"text":"fixture nested"}}"#,
            14=>r#"{"result":[1],"text":"fixture outer"}"#,
            _=>unreachable!()
        }).map_err(|_|())
    }
}
fn take(events:&[Vec<u64>],consumed:&mut usize)->AppResult<Receipt>{
    let e=events.get(*consumed).ok_or(AppError::Hold)?;
    *consumed+=1;
    match e[0]{
        0=>Err(AppError::Rendered),
        1=>Ok(Receipt{status:StatusCode::from_u16(u16::try_from(e[1]).map_err(|_|AppError::Hold)?).map_err(|_|AppError::Hold)?,body:e[2]}),
        _=>Err(AppError::Hold)
    }
}
""" + helpers + "\nfn whisper(external:bool,events:&[Vec<u64>],consumed:&mut usize)->AppResult<Value>{\n" + whisper + \
        "\nfn cloudflare(events:&[Vec<u64>],consumed:&mut usize)->AppResult<Value>{\n    let response=take(events,consumed)?;\n" + cf + "\n}\n" + "".join(wrappers)+r"""
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let (mode,hi,lo,events):(u8,u64,u64,Vec<Vec<u64>>)=serde_json::from_str(&line.unwrap()).unwrap();
        let elapsed=((hi as u128)<<64)|(lo as u128);
        let mut consumed=0;
        let result=match mode{
            0=>wrap_external_test(whisper(true,&events,&mut consumed),elapsed),
            1=>wrap_groq_test(whisper(false,&events,&mut consumed),elapsed),
            2=>wrap_cloudflare_test(cloudflare(&events,&mut consumed),elapsed),
            _=>None
        };
        match result{
            None=>println!("HOLD"),
            Some(body)=>println!("{}",json!({"consumed":consumed,"http_status":200,"body":body}))
        }
    }
}
"""


def batch(binary,cases):
    data="".join(json.dumps(x)+"\n" for x in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def shape(value):
    if isinstance(value,dict):
        return {k:shape(v) for k,v in value.items()}
    if isinstance(value,list):
        return [shape(v) for v in value]
    return type(value)


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    cases=[]
    elapses=((0,0),(0,MAX),(1,0),(MAX,42))
    for mode in range(3):
        events=[[0,0,0],[1,204,1],[1,200,2],[1,201,3],[1,299,4],[1,200,5],[1,200,6]]
        if mode==2:
            events += [[1,200,b] for b in range(7,15)]
        for s in (100,199,300,399,400,401,422,429,499,500,599,600,999):
            events.append([1,s,0 if mode==2 else 16])
        if mode!=2:
            events += [[1,403,b] for b in range(15,20)]
        for length in (1,2):
            for events_seq in itertools.product(events,repeat=length):
                for hi,lo in elapses:
                    cases.append([mode,hi,lo,list(events_seq)])
    # Body marker of a replaced first response is deliberately not inspected.
    cases += [[0,1,123,[[1,s,0],[1,200,3]]] for s in (400,422)]
    # Later unqualified receipt ignored after terminal first receipt.
    cases += [[mode,1,0,[[1,200,3],[1,65536,0]]] for mode in range(3)]
    holds=[[0,0,0,[]],[0,0,0,[[1,200,0]]],[0,0,0,[[1,403,0]]],
           [1,0,0,[[1,200,7]]],[2,0,0,[[1,99,3]]],[0,0,0,[[1,1000,16]]],
           [0,0,0,[[1,400,0],[1,65536,3]]],[3,0,0,[[1,200,3]]]]

    with tempfile.TemporaryDirectory(prefix="vr-asr-virtual-receipts-") as temp:
        src=Path(temp)/"oracle.rs"
        rust=Path(temp)/"oracle"
        src.write_text(original_source())
        errors=[]
        for serde_json,http in itertools.product(sorted(deps.glob("libserde_json-*.rlib")),sorted(deps.glob("libhttp-*.rlib"))):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                              "--extern",f"serde_json={serde_json}","--extern",f"http={http}","-o",str(rust)],
                             capture_output=True,timeout=60)
            if p.returncode==0:
                break
            errors.append(p.stderr.decode(errors="replace")[-1600:])
        else:
            raise RuntimeError("cached Rust oracle unavailable: "+repr(errors))
        exact=incomplete=0
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            if a=="HOLD":
                assert b=="HOLD",(case,a,b)
                incomplete+=1
                continue
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual and shape(expected)==shape(actual),(case,expected,actual)
            exact+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {exact} exact ASR receipt transitions/DTOs, {incomplete} missing receipt holds, "
              f"{len(holds)} conservative envelope holds; fixed fictional markers only")


if __name__=="__main__":
    main()
