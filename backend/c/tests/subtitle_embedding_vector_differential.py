#!/usr/bin/env python3
"""Exact extracted Rust embedding response-only policy, no transport or DB."""
import json
import math
import os
import pathlib
import random
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_EMBEDDING_VECTOR_TEST",
                             ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_embedding_vector_test"))

def source():
    text=(ROOT/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
    a=text.index('        let vector = value["embedding"]')
    b=text.index('        return Ok(vector);',a)+len('        return Ok(vector);')
    local=text[a:b]
    a=text.index('        let raw = data\n')
    b=text.index('        return Ok(vector);',a)+len('        return Ok(vector);')
    remote=text[a:b]
    return """
use serde_json::Value;
use std::io::Read;
enum AppError {Unavailable(String)}
type AppResult<T> = Result<T,AppError>;
struct Settings {dimensions:usize}
fn local(settings:&Settings,value:Value) -> AppResult<Vec<f32>> {
""" + local + """
}
fn openai(settings:&Settings,data:Value) -> AppResult<Vec<f32>> {
""" + remote + """
}
fn main(){
    let args:Vec<String>=std::env::args().collect();
    let mode=&args[1];
    let settings=Settings{dimensions:args[2].parse().unwrap()};
    let mut payload=String::new();
    std::io::stdin().read_to_string(&mut payload).unwrap();
    let parsed:Value=match serde_json::from_str(&payload) {
        Ok(v)=>v,
        Err(_)=>{println!("{}",if mode=="local" {"local embedding response malformed JSON"}
                     else {"embedding endpoint returned malformed JSON"});return;}
    };
    let res=if mode=="local"{local(&settings,parsed)}else{openai(&settings,parsed)};
    match res {
      Ok(v)=>{print!("ok {}",v.len());for x in v{print!(" {:08x}",x.to_bits());}println!();}
      Err(AppError::Unavailable(msg))=>println!("{msg}")
    }
}
"""

def main():
    cases=[]
    def case(mode,dim,value,raw=False):
        cases.append((mode,dim,value if raw else json.dumps(value,ensure_ascii=False)))
    def vector(mode,n,values):
        case(mode,n,{"embedding":values} if mode=="local" else {"data":[{"embedding":values}]})
    # Values at binary32 max and halfway to its overflow, tiny normal/subnormals.
    fmax=float.fromhex("0x1.fffffep127")
    midpoint=float.fromhex("0x1.ffffffp127")
    nums=[0,-0.0,1,-1,0.1,123456789,2**53,2**64-1,2**64,1e-300,1e-46,1e-45,1e-38,
          2.0**-150,math.nextafter(2.0**-150,math.inf),math.nextafter(2.0**-150,0),
          3.4028234e38,fmax,math.nextafter(fmax,math.inf),
          math.nextafter(midpoint,-math.inf),midpoint,math.nextafter(midpoint,math.inf),
          1e39,-1e39,1e300,-1e300,None,True,False,"1",[],{}]
    for mode in ("local","openai"):
        for values in [[],[0],[0,-0.0],[1],[0,1],[1,2],[1,2,"bad"],[1,2,None],
                       [1]*4096,[0]*4096,[1]*4097,[1]*4096+[[1]],[1]*5000+["bad"]]:
            for dim in [1,2,3,4096]:
                vector(mode,dim,values)
        for n in nums:
            vector(mode,1,[n]);vector(mode,2,[1,n])
            if isinstance(n,(float,int)) and not isinstance(n,bool):
                vector(mode,1,[-n])
        for missing in [None,{},[],1,True,"embedding",{"embedding":1},{"embedding":[]},{"embedding":None},
                        {"data":None},{"data":[]},{"data":[None]},{"data":[{"embedding":1},{"embedding":[1]}]}]:
            case(mode,1,missing)
        key="embedding" if mode=="local" else "data"
        valid='[1,2]' if mode=="local" else '[{"embedding":[1,2]}]'
        case(mode,2,'{"'+key+'":false,"'+key+'":'+valid+'}',True)
        case(mode,2,'{"'+key+'":'+valid+',"'+key+'":false}',True)
        case(mode,2,'{"'+key+'\\u0000":false,"'+key+'":'+valid+'}',True)
        case(mode,1,'{"'+key+'":',True)
        case(mode,2,'{"'+key+'":'+('[1,-0]' if mode=='local' else '[{"embedding":[1,-0]}]')+'}',True)
        case(mode,1,'{"'+key+'":'+('[1e999]' if mode=="local" else '[{"embedding":[1e999]}]')+'}',True)
        if mode=="openai":
            case(mode,2,'{"data":[{"embedding":false,"embedding":[1,2]},{"embedding":[3,4]}]}',True)
            case(mode,2,'{"data":[{"embedding":[1,2],"embedding":false}]}',True)
        rng=random.Random(24612)
        for _ in range(100):
            values=[rng.choice([rng.uniform(-1e5,1e5),rng.uniform(-1e-40,1e-40),0,0.125])
                    for _ in range(rng.randint(1,24))]
            vector(mode,len(values),values)
    with tempfile.TemporaryDirectory(prefix="vr-embedding-vector-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="embedding-vector-source-oracle"\nversion="0.0.0"\n'
                                    'edition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/embedding-vector-source-oracle"
        mismatches=[]
        conservative=[]
        signed_zero=[]
        for i,(mode,dim,payload) in enumerate(cases):
            args=[mode,str(dim)]
            expect=subprocess.check_output([str(rust),*args],input=payload,text=True,timeout=5)
            got=subprocess.check_output([str(C),*args],input=payload,text=True,timeout=5)
            if got!=expect:
                # Exact raw decimal immediately above f32::MAX: serde_json's
                # non-roundtrip f64 parser rounds it down; yyjson does not.
                # C intentionally rejects this ambiguous remote upper limit.
                if (mode=='openai' and '3.402823466385289e+38' in payload and
                    expect.startswith('ok ') and got=='embedding vector contains invalid values\n'):
                    conservative.append(i)
                # yyjson tags raw -0 as integer zero, serde_json retains -0.0.
                # Original vector_literal canonicalizes both as '0'.
                elif ('[1,-0]' in payload and expect=='ok 2 3f800000 80000000\n' and
                      got=='ok 2 3f800000 00000000\n'):
                    signed_zero.append(i)
                else: mismatches.append((i,mode,dim,payload[:130],expect[:130],got[:130]))
        assert not mismatches,mismatches
        assert len(conservative)==3,conservative
        assert len(signed_zero)==2,signed_zero
        raw='{"embedding":[1]}'
        exact=raw+' '*(1024*1024-len(raw)); above=exact+' '
        for binary in (rust,C):
            assert subprocess.check_output([str(binary),"local","1"],input=exact,text=True).startswith("ok")
        assert subprocess.check_output([str(rust),"local","1"],input=above,text=True).startswith("ok")
        assert subprocess.check_output([str(C),"local","1"],input=above,text=True)=="embedding response exceeds byte budget\n"
        for dim in (0,4097):
            assert subprocess.check_output([str(C),"local",str(dim)],input=raw,text=True)=="invalid embedding response arguments\n"
    print(f"PASS {len(cases)-len(conservative)-len(signed_zero)} exact Rust/C embedding response cases (f32 bits/errors), {len(conservative)} conservative decimal edges, {len(signed_zero)} signed-zero parser edges; byte/dimension bounds")
if __name__=="__main__":main()
