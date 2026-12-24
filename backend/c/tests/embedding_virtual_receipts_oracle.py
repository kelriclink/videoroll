#!/usr/bin/env python3
"""Three virtual receipt ledger vs original Rust loop; no transport/clock/sleep."""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]


def fragment(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


def replace_once(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def oracle_source():
    text = (ROOT / "rust/src/subtitle_embedding_infer_v1.rs").read_text()
    loop = fragment(text, '    let mut latest_error = "embedding request failed"', "\n}\nfn vector_component")
    request = fragment(loop, "        let request = client", "        let response = match request")
    loop = replace_once(loop, request, """        let request = match events.get(attempt) {
            Some(event)=>{*consumed+=1; receipt(event)?},
            None=>return Err(AppError::Hold),
        };
""")
    sleep = "tokio::time::sleep(Duration::from_millis(250 * (attempt + 1))).await;"
    assert loop.count(sleep) == 2
    loop = loop.replace(sleep, "delays.push(250 * (attempt + 1));")
    loop = replace_once(loop, "response.json().await", "response.json()")

    endpoint = (ROOT / "rust/src/subtitle_remaining_v1.rs").read_text()
    dto = fragment(endpoint, "    let expected = settings.dimensions;", "\n}\n\nfn env(")
    dto = replace_once(dto, "    let vector = crate::subtitle_embedding_infer_v1::embed(&settings, text).await?;\n", "")
    dto = replace_once(dto, "Ok(Json(json!({", "json!({")
    dto = replace_once(dto, "})))", "})")
    errors = (ROOT / "rust/src/error.rs").read_text()
    assert "Self::Upstream(_) | Self::Unavailable(_) => StatusCode::BAD_GATEWAY," in errors
    public = fragment(errors, "StatusCode::BAD_GATEWAY => ", ",\n")
    assert public == 'StatusCode::BAD_GATEWAY => "upstream temporarily unavailable".to_string()'
    return r"""
use serde_json::{Value,json};
use http::StatusCode;
type AppResult<T> = Result<T,AppError>;
enum AppError {Unavailable(String), Hold}
struct Settings {dimensions:usize, provider:String, model:String}
struct FixtureResponse {status:StatusCode, body:Option<String>}
impl FixtureResponse {
    fn status(&self)->StatusCode{self.status}
    fn json(self)->Result<Value,()>{
        serde_json::from_str(self.body.as_deref().unwrap()).map_err(|_|())
    }
}
struct FixtureError {timeout:bool}
impl FixtureError {fn is_timeout(&self)->bool{self.timeout}}
fn specimen(v:&[u64])->AppResult<Option<String>>{
    Ok(Some(match v[2] {
        1=>"{".into(),2=>r#"{"data":[]}"#.into(),3=>r#"{"data":[{"embedding":[true]}]}"#.into(),
        6=>r#"{"data":[{"embedding":[0.5,-0.25]},{"embedding":[true]}]}"#.into(),
        7=>r#"{"data":[{}, {"embedding":[0.5,-0.25]}]}"#.into(),
        4|5 if v[3]<=4097 => {
            let tokens=["0.5","-0.25","0","1.5","-0.0"];
            let body=(0..v[3]).map(|i| if v[2]==5 {"0"} else {tokens[(i%5) as usize]})
                .collect::<Vec<_>>().join(",");
            format!(r#"{{"data":[{{"embedding":[{body}]}}]}}"#)
        },
        _=>return Err(AppError::Hold),
    }))
}
fn receipt(v:&[u64])->AppResult<Result<FixtureResponse,FixtureError>>{
    match v[0]{
        0|1=>Ok(Err(FixtureError{timeout:v[0]==1})),
        2=>{
            let status=StatusCode::from_u16(u16::try_from(v[1]).map_err(|_|AppError::Hold)?)
                .map_err(|_|AppError::Hold)?;
            let body=if status.is_success(){specimen(v)?} else {None};
            Ok(Ok(FixtureResponse{status,body}))
        },
        _=>Err(AppError::Hold)
    }
}
fn run(settings:&Settings,events:&[Vec<u64>],consumed:&mut usize,delays:&mut Vec<usize>)->AppResult<Vec<f32>>{
""" + loop + r"""
}
fn dto(settings:&Settings,vector:&[f32])->Value{
""" + dto + r"""
}
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let (dimensions,events):(usize,Vec<Vec<u64>>)=serde_json::from_str(&line.unwrap()).unwrap();
        if dimensions<1 || dimensions>4096 || events.len()>3 {println!("HOLD");continue;}
        let settings=Settings{dimensions,provider:"fixture-provider".into(),model:"fixture-model".into()};
        let mut consumed=0;let mut delays=Vec::new();
        match run(&settings,&events,&mut consumed,&mut delays){
            Ok(v)=>println!("{}",json!({"consumed":consumed,"delays":delays,"http_status":200,
                "receipt":dto(&settings,&v),"internal_error":null,"vector_bits":v.iter().map(|x|x.to_bits()).collect::<Vec<_>>() })),
            Err(AppError::Unavailable(message))=>{
                let code=StatusCode::BAD_GATEWAY;
                let public=match code{
""" + public + r""",_=>unreachable!()};
                println!("{}",json!({"consumed":consumed,"delays":delays,"http_status":code.as_u16(),
                    "receipt":{"detail":public},"internal_error":message,"vector_bits":[]}));
            },
            Err(AppError::Hold)=>println!("HOLD"),
        }
    }
}
"""


def batch(binary, cases):
    data = "".join(json.dumps(case) + "\n" for case in cases).encode()
    lines = subprocess.check_output([str(binary)], input=data, timeout=90).decode().splitlines()
    assert len(lines) == len(cases), (len(lines), len(cases))
    return lines


def main():
    binary = Path(sys.argv[1]).resolve()
    deps = Path(os.environ.get("VIDEOROLL_RUST_DEPS", ROOT / "rust/target/release/deps")).resolve()
    statuses = (100,199,300,399,400,428,429,430,499,500,599,600,999)
    events = [[0,0,0,0], [1,0,0,0]]
    events += [[2,s,0,0] for s in statuses]
    events += [[2,200,4,2], [2,299,5,2], [2,204,1,0], [2,200,2,0], [2,200,3,0],
               [2,201,4,1], [2,200,6,0], [2,200,7,0]]
    cases = [[2, list(seq)] for length in (1,2,3) for seq in itertools.product(events, repeat=length)]
    # Exact zero/nonzero/negative-zero f32 bits, length and dimension boundaries.
    for dim, count, body in itertools.product((1,5,4096), (0,1,5,4096,4097), (4,5)):
        cases.append([dim, [[2,200,body,count]]])
    # Missing virtual receipt is indistinguishable from no further evidence;
    # invalid status/body/numeric envelope does not claim Rust parity.
    holds = [[2,[]], [0,[[2,200,4,2]]], [4097,[[2,200,4,2]]],
             [2,[[2,99,0,0]]], [2,[[2,1000,0,0]]], [2,[[2,65536,0,0]]],
             [2,[[2,200,0,0]]], [2,[[2,200,8,1]]], [2,[[2,200,4,4098]]]]
    # Ignored later impossible receipt must not erase a terminal result.
    cases += [[2, [[2,200,4,2],[2,65536,8,4098]]],
              [2, [[2,403,0,0],[2,65536,8,4098]]],
              [2, [[2,200,1,0],[2,65536,8,4098]]]]

    with tempfile.TemporaryDirectory(prefix="vr-embedding-virtual-receipts-") as temp:
        path = Path(temp)
        source, rust = path/"oracle.rs", path/"oracle"
        source.write_text(oracle_source())
        errors = []
        for serde_json, http in itertools.product(sorted(deps.glob("libserde_json-*.rlib")),
                                                  sorted(deps.glob("libhttp-*.rlib"))):
            p = subprocess.run(["rustc","--edition","2024",str(source),"-L",f"dependency={deps}",
                "--extern",f"serde_json={serde_json}","--extern",f"http={http}","-o",str(rust)],
                capture_output=True,timeout=60)
            if p.returncode==0:
                break
            errors.append(p.stderr.decode(errors="replace")[-1600:])
        else:
            raise RuntimeError("cached original loop oracle unavailable: "+repr(errors))
        exact = partial = 0
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            if a=="HOLD":
                assert b=="HOLD",(case,a,b)
                partial += 1
                continue
            expected,got=json.loads(a),json.loads(b)
            assert expected==got,(case,expected,got)
            exact += 1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {exact} exact original virtual receipt outcomes, {partial} incomplete virtual holds, "
              f"{len(holds)} conservative envelope holds, fixed fictional specimens only")


if __name__ == "__main__":
    main()
