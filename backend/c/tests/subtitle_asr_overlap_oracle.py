#!/usr/bin/env python3
"""Original ASR overlap Rust/C differential, synthetic text/timing only."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_asr_overlap_fixture"
MAX=(1<<64)-1
WHITE=[*range(9,14),32,0x85,0xa0,0x1680,*range(0x2000,0x200b),0x2028,0x2029,0x202f,0x205f,0x3000]
RANGES=[(0,0x7f),(0x3040,0x30ff),(0x3400,0x9fff),(0xf900,0xfaff),(0xff01,0xff5e)]
PUNCT=[0x3001,0x3002,0x3011,0x300b,0x300d,0x300f,0x201d,0x2019]

def extracted():
    src=(ROOT/"rust/src/media/asr_overlap.rs").read_text()
    core=src[src.index("use unicode_normalization::"):src.index("#[cfg(test)]")]
    cues=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=cues[cues.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):cues.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    assert "overlap.saturating_mul(5)" in core and ".max_by_key" in core and "nfkc()" in core
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
"""+cue+core+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic overlap JSON invalid"})
    };
    let body=match v["op"].as_str().unwrap(){
        "reconcile"=>json!(reconcile(serde_json::from_value::<Vec<SubtitleCue>>(v["cues"].clone()).unwrap())),
        "tokens"=>json!(tokens(v["text"].as_str().unwrap())),
        "token_probe"=>json!(v["text"].as_str().unwrap().chars().map(|c|tokens(&c.to_string())).collect::<Vec<_>>()),
        _=>unreachable!()
    };json!({"status":200,"body":body})
}
fn main(){
    use std::io::Read;let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
"""
def same(x,y):
    if type(x) is not type(y):return False
    if isinstance(x,dict):return x.keys()==y.keys() and all(same(x[k],y[k]) for k in x)
    if isinstance(x,list):return len(x)==len(y) and all(same(a,b) for a,b in zip(x,y))
    if type(x) is float:return struct.pack("!d",x)==struct.pack("!d",y)
    return x==y
def cue(a,b,text,**extra):return dict(start_ms=a,end_ms=b,text=text,**extra)
def reconcile(*cues):return dict(op="reconcile",cues=cues)
def probe(s,scalar=False):return dict(op="token_probe" if scalar else "tokens",text=s)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-asr-overlap-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-asr-overlap-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\nunicode-normalization="=0.1.26"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=240)
        rust=root/"target/debug/vr-asr-overlap-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,points=None,summary=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,points=points,summary=summary))
        domain=sorted(set(WHITE+PUNCT).union(*(range(a,b+1) for a,b in RANGES)))
        for i in range(0,len(domain),1024):
            pts=domain[i:i+1024]
            case("exhaustive tokens "+str(i),probe("".join(map(chr,pts)),True),points=pts)
        ws="".join(map(chr,WHITE))
        case("grouped tokens fullwidth ASCII and apostrophes",probe("ＡＢc１２ don’t DON'T a'b'c 'x' x’ y’Z 中神かな。x\0y"))
        case("single apostrophe only",probe("a'b'c d’e’f Ａ’ｂ'Ｃ"))
        case("token offsets UTF8",probe("  Ａbc中，a'B ひらがな\0x"))
        case("all punctuation and whitespace",probe(ws+"。！？、{}\\'\0"))
        case("empty",reconcile(),summary=[])
        case("sort before whitespace collapse",reconcile(cue(0,1000,"z"),cue(0,1000," a ",secondary_text="first"),cue(0,1000,"a",secondary_text="second")),summary=[(0,1000,"a z")])
        case("stable raw tie retains previous secondary",reconcile(cue(0,1000,"same",secondary_text="first",confidence=0.1),cue(0,1000,"same",secondary_text="second",confidence=0.9)),summary=[(0,1000,"same")])
        case("drop blank and nonpositive",reconcile(cue(0,0,"x"),cue(2,1,"y"),cue(1,2,ws),cue(3,4,"  a"+ws+"b  ")),summary=[(3,4,"a b")])
        case("disjoint repeats retained",reconcile(cue(10000,12000,"yes"),cue(12000,14000,"yes")),summary=[(10000,12000,"yes"),(12000,14000,"yes")])
        case("continuation suffix",reconcile(cue(39000,44000,"The best way of making it square"),cue(40500,46000,"making it square is to calculate the diagonal length")),summary=[(39000,46000,"The best way of making it square is to calculate the diagonal length")])
        case("fuzzy duplicate",reconcile(cue(40000,44000,"then we install the panel"),cue(40200,45300,"and then we install the panels here")),summary=[(40000,45300,"and then we install the panels here")])
        case("multi-cue continuation",reconcile(cue(39000,41000,"the best way"),cue(41000,44000,"is to calculate the diagonal"),cue(40200,45500,"the best way is to calculate the diagonal length")),summary=[(39000,45500,"the best way is to calculate the diagonal length")])
        for a,b in [("Turn the valve on","Turn the valve off"),("The answer is yes","The answer is no"),("yes","yes")]:
            case("distinct tiny overlap "+a,reconcile(cue(10000,12000,a),cue(11990,14000,b)),summary=[(10000,11990,a),(11990,14000,b)])
        for d in [80,200]:
            case("short duplicate substantial "+str(d),reconcile(cue(40000,40000+d,"yes"),cue(40000,40000+d,"yes")),summary=[(40000,40000+d,"yes")])
        case("nested distinct join",reconcile(cue(10000,15000,"main speaker continues talking"),cue(11000,12000,"short audience response")),summary=[(10000,15000,"main speaker continues talking short audience response")])
        case("Chinese suffix",reconcile(cue(0,2000,"今天学习电路"),cue(1000,3000,"学习电路原理")),summary=[(0,3000,"今天学习电路原理")])
        case("normalized fullwidth equality chooses longer raw",reconcile(cue(0,1000,"Hello world!"),cue(0,1000,"ＨＥＬＬＯ ＷＯＲＬＤ")),summary=[(0,1000,"Hello world!")])
        case("raw suffix punctuation",reconcile(cue(0,1000,"alpha bravo charlie"),cue(500,1500,"bravo charlie, delta")),summary=[(0,1500,"alpha bravo charlie, delta")])
        case("short meaningless common suffix",reconcile(cue(0,1000,"one a b"),cue(500,1500,"a b two")))
        case("two meaningful normalized words",reconcile(cue(0,1000,"one alpha beta"),cue(500,1500,"alpha beta two")),summary=[(0,1500,"one alpha beta two")])
        case("equal token spelling/case raw preference",reconcile(cue(0,1000,"YES!"),cue(1,1000,"yes")))
        case("punct-only raw join",reconcile(cue(0,1000,"text"),cue(500,1500,"!")),summary=[(0,1500,"text!")])
        case("right CJK or left CJK no ASCII space",reconcile(cue(0,1000,"left"),cue(500,1500,"右")),summary=[(0,1500,"left右")])
        case("tiny overlap previous clip priority",reconcile(cue(0,1000,"a"),cue(900,1800,"b")),summary=[(0,900,"a"),(900,1800,"b")])
        case("tiny overlap next clip when first start gap small",reconcile(cue(0,200,"a"),cue(100,1000,"b")),summary=[(0,200,"a"),(200,1000,"b")])
        case("tiny overlap forced merge",reconcile(cue(0,100,"a"),cue(70,140,"b")),summary=[(0,140,"a b")])
        case("confidence secondary original preserve",reconcile(cue(0,1000,"alpha",confidence=-0.25,secondary_text="未使用😀"),cue(500,1500,"beta",confidence=0.75,secondary_text="other")),summary=[(0,1500,"alpha beta")])
        case("confidence signed zeros forward",reconcile(cue(0,1000,"a",confidence=-0.0),cue(500,1500,"b",confidence=0.0)))
        case("confidence signed zeros reverse",reconcile(cue(0,1000,"a",confidence=0.0),cue(500,1500,"b",confidence=-0.0)))
        case("confidence both negative zero",reconcile(cue(0,1000,"a",confidence=-0.0),cue(500,1500,"b",confidence=-0.0)))
        case("confidence both positive zero",reconcile(cue(0,1000,"a",confidence=0.0),cue(500,1500,"b",confidence=0.0)))
        case("confidence omitted and negative",reconcile(cue(0,1000,"a"),cue(500,1500,"b",confidence=-1)))
        case("u64 saturated overlap ratio",reconcile(cue(0,MAX-1,"alpha"),cue(1,MAX,"beta")),summary=[(0,MAX,"alpha beta")])
        case("u64 near maximum clip",reconcile(cue(MAX-2000,MAX-1000,"a"),cue(MAX-1100,MAX,"b")),summary=[(MAX-2000,MAX-1100,"a"),(MAX-1100,MAX,"b")])
        case("zero NUL plus text",reconcile(cue(0,1000,"a\0b"),cue(500,1500,"b\0c")))
        case("duplicate metadata keys last",raw='{"op":"reconcile","cues":[{"start_ms":1,"start_ms":0,"end_ms":1000,"text":"old","text":"new","confidence":0.25}]}',summary=[(0,1000,"new")])
        for n in (511,512,513):
            a=" ".join(f"w{j}" for j in range(n))
            b=" ".join(f"w{j}" if j!=n//2 else "different" for j in range(n))
            case("fuzzy 512 boundary "+str(n),reconcile(cue(0,1000,a),cue(500,1500,b)))
        rng=random.Random(49)
        words=["alpha","beta","gamma","yes","no","panel","panels","delta","学习","电路","原理","ＡＢ","a'b","don’t",",","！","\0"]
        for i in range(180):
            rows=[]
            for j in range(rng.randrange(0,12)):
                a=rng.randrange(0,4000);b=rng.randrange(0,4000)
                if rng.randrange(4):a,b=sorted((a,b))
                t=rng.choice([" ","\t",ws]).join(rng.choices(words,k=rng.randrange(0,16)))
                rows.append(cue(a,b,t,confidence=rng.choice([None,0.1,0.25,1,-1]),secondary_text=rng.choice([None,"aux😀"])))
            case("generated "+str(i),reconcile(*rows))
        case("invalid JSON",raw='{"op":')
        case("unsupported main text",reconcile(cue(0,1,"😀")),held=True)
        case("unsupported arbitrary alnum Unicode",probe("straße"),held=True)
        case("too many probe scalars",probe("x"*4097,True),held=True)
        case("too many tokens",probe("中"*2049),held=True)
        case("raw primary length",reconcile(cue(0,1,"x"*65537)),held=True)
        case("too many cues",reconcile(*([cue(0,1,"x")]*10001)),held=True)
        case("input bytes",reconcile(cue(0,1,"x",secondary_text="x"*(8*1024*1024))),held=True)
        case("output charge",reconcile(cue(0,1,"x",secondary_text="x"*(6*1024*1024))),held=True)
        case("whole number outside domain",raw='{"op":"tokens","text":"x","ignored":1e2}',held=True)
        case("typed cue not qualified",reconcile(cue(0,1,"x",confidence="x")),held=True)
        case("work budget repeated independent overlap pairs",reconcile(*[cue(i*2000+j*500,i*2000+1000+j*500," ".join((["w"]*1000)+[f"last{j}"])) for i in range(60) for j in range(2)]),held=True)
        passed=held=scalar_count=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=30).stdout)[0]
            if q["points"] is not None:
                assert actual["status"]==200 and expected["status"]==200,(q["name"],actual["status"],expected["status"])
                assert len(actual["body"])==len(expected["body"])==len(q["points"])
                mismatches=[(hex(cp),a,b) for cp,a,b in zip(q["points"],actual["body"],expected["body"]) if a!=b]
                assert not mismatches,(q["name"],mismatches)
                scalar_count+=len(q["points"])
            assert same(actual,expected),(q["name"],actual,expected)
            if q["summary"] is not None:
                assert [(r["start_ms"],r["end_ms"],r["text"]) for r in actual["body"]]==q["summary"],(q["name"],actual,q["summary"])
            passed+=1
        assert scalar_count==len(domain)
        print("PASS",passed,"exact original Rust/C synthetic ASR overlap cases;",scalar_count,"qualified scalar token probes;",held,"explicit holds",flush=True)
if __name__=="__main__":main()
