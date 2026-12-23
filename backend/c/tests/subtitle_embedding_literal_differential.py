#!/usr/bin/env python3
"""Pure original Rust vector formatting + RAG zero gate; no DB or inference."""
import math
import os
import pathlib
import random
import struct
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_EMBEDDING_LITERAL_TEST",
                             ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_embedding_literal_test"))

def source():
    t=(ROOT/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
    start=t.index("fn vector_component(")
    stop=t.index("#[cfg(test)]",start)
    fmt=t[start:stop]
    t=(ROOT/"rust/src/rag_original_v1.rs").read_text()
    start=t.index("    if v.iter().all(|x| *x == 0.)")
    stop=t.index("    // CASE guards",start)
    gate=t[start:stop]
    return """
use std::io::Read;
enum AppError{Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
""" + fmt + """
mod embedding{pub use super::vector_literal;}
fn rag(v:Vec<f32>)->AppResult<String>{
""" + gate + """
    Ok(literal)
}
fn main(){
    let args:Vec<String>=std::env::args().collect();
    let mut input=String::new();
    std::io::stdin().read_to_string(&mut input).unwrap();
    let v=input.split_whitespace().map(|word|f32::from_bits(u32::from_str_radix(word,16).unwrap())).collect::<Vec<_>>();
    if args[1]=="rag" {
        match rag(v){Ok(literal)=>println!("{literal}"),Err(AppError::Unavailable(s))=>println!("{s}")}
    }else{println!("{}",vector_literal(&v))}
}
"""

def float_bits(f):
    return struct.unpack(">I",struct.pack(">f",f))[0]

def encode(bits):
    return " ".join(f"{b:08x}" for b in bits)

def main():
    cases=[]
    def case(bits,mode="literal"):
        cases.append((mode,bits))
    for bits in [[],[0],[0x80000000],[0,0x80000000],[1],[0x80000001],[0,1,0x80000000],
                 [float_bits(x) for x in [.5,-.25,.125,1.2e-7,.123456789]],
                 [0x7f7fffff,0xff7fffff,0x00800000,1,0x007fffff]]:
        case(bits);case(bits,"rag")
    for e in range(-45,39):
        center=float_bits(10.0**e)
        around=[x for x in range(max(0,center-16),min(0x7f800000,center+17))]
        case(around+[x|0x80000000 for x in around])
    # Full exponent range, mantissa extrema and representative decimal ties.
    for exp in range(0,255):
        vals=[(exp<<23)|m for m in [0,1,2,0x000004,0x3fffff,0x400000,0x7ffffe,0x7fffff]]
        case(vals+[v|0x80000000 for v in vals])
    rng=random.Random(20261223)
    finite=[]
    while len(finite)<16384:
        bits=rng.getrandbits(32)
        if bits&0x7f800000!=0x7f800000:finite.append(bits)
    for i in range(0,len(finite),4096):
        case(finite[i:i+4096]);case(finite[i:i+4096],"rag")
    with tempfile.TemporaryDirectory(prefix="vr-embedding-literal-oracle-") as tmp:
        p=pathlib.Path(tmp)
        (p/"main.rs").write_text(source())
        oracle=p/"literal-source-oracle"
        subprocess.run(["rustc","--edition=2021","-o",str(oracle),str(p/"main.rs")],
                       check=True,timeout=120)
        for i,(mode,bits) in enumerate(cases):
            data=encode(bits)
            expected=subprocess.check_output([str(oracle),mode],input=data,text=True,timeout=5)
            actual=subprocess.check_output([str(C),mode],input=data,text=True,timeout=5)
            if actual!=expected:
                a=actual.strip().strip("[]").split(",");e=expected.strip().strip("[]").split(",")
                mismatches=[(j,f"{bits[j]:08x}",x,y) for j,(x,y) in enumerate(zip(e,a)) if x!=y]
                raise AssertionError((i,mode,mismatches[:10],len(mismatches)))
        # Alternate FP rounding modes and non-default thread locale, restored
        # in test executable (including prior FE_INEXACT flag).
        sample=[float_bits(.123456789),float_bits(-.00000012),float_bits(1e9),0x7f7fffff,1]
        data=encode(sample)
        expected=subprocess.check_output([str(oracle),"literal"],input=data,text=True)
        names=subprocess.check_output(["locale","-a"],text=True).splitlines()
        alt=next((name for name in names if name not in ("C","POSIX")),None)
        for rounding in ["nearest","down","up","zero"]:
            args=[str(C),"literal",rounding]+([alt] if alt else [])
            assert subprocess.check_output(args,input=data,text=True,timeout=5)==expected
        for bits in [[0x7f800000],[0x7fc00000],[0x7f800001],[0xff800000],[1]*4097]:
            out=subprocess.check_output([str(C),"literal"],input=encode(bits),text=True)
            assert out.strip()==("invalid embedding literal arguments" if len(bits)>4096 else
                                 "embedding literal requires finite values")
    print(f"PASS {len(cases)} original Rust/C literal and zero gate vectors, {sum(len(v) for _,v in cases)} f32 components; locale/fenv restoration and finite/dimension safety")
if __name__=="__main__":main()
