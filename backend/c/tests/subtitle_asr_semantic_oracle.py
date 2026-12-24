#!/usr/bin/env python3
"""Exact extracted Rust semantic helper differential; fictional marker words only."""
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

SOURCE=Path(__file__).resolve().parents[3]/"rust/src/media/asr.rs"

def extracted():
    source=SOURCE.read_text()
    # Remove only source derive/serde metadata: retain the struct fields and every helper exactly.
    begin=source.index("struct ExternalWhisperWord {")
    end=source.index("fn stitch_word_window(",begin)
    original=source[begin:end].replace("    #[serde(default)]\n","")
    return "#[derive(Clone)]\n"+original+r'''
use serde_json::{Value,json};
fn main() {
    let input:Value=serde_json::from_reader(std::io::stdin()).unwrap();
    let result=input.as_array().unwrap().iter().map(|r|{
        let words=r["words"].as_array().unwrap().iter().map(|w|ExternalWhisperWord{
          start:w["start"].as_i64().unwrap() as f64/1024.,
          end:w["end"].as_i64().unwrap() as f64/1024.,
          text:w["text"].as_str().unwrap().to_owned(),
          probability:w["probability"].as_i64().map(|p|p as f64/1024.),
        }).collect();
        let chunks=semantic_word_chunks(words,r["hard"].as_i64().unwrap() as f64/1024.,r["max_chars"].as_u64().unwrap() as usize);
        let body=chunks.iter().map(|w|{
          let t=join_external_words(w);
          json!({"word_count":w.len(),"start":w[0].start,"end":w.iter().map(|v|v.end).fold(0.,f64::max),
            "text":t,"terminal":terminal_asr_punctuation(&t),"confidence":word_confidence(w)})
        }).collect::<Vec<_>>();
        json!({"status":200,"body":body})
    }).collect::<Vec<_>>();
    println!("{}",serde_json::to_string(&result).unwrap());
}
'''

def word(start,end,text,p=None):
    return dict(start=start,end=end,text=text,probability=p)
def req(words,hard=8192,max_chars=80):
    return dict(words=words,hard=hard,max_chars=max_chars)
def execute(driver,cases):
    with tempfile.TemporaryDirectory(prefix="vr-semantic-marker-oracle-") as t:
        p=Path(t);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-semantic-marker-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        exact=[c for _,c,hold in cases if not hold]
        expected=iter(json.loads(subprocess.run([str(p/"target/debug/vr-semantic-marker-oracle")],input=json.dumps(exact,ensure_ascii=False).encode(),capture_output=True,check=True,timeout=45).stdout))
        passed=held=groups=0
        for label,c,hold in cases:
            actual=json.loads(subprocess.run([str(driver)],input=json.dumps(c,ensure_ascii=False).encode(),capture_output=True,check=True,timeout=15).stdout)
            if hold:
                assert actual=={"status":503},(label,actual)
                held+=1;continue
            wanted=next(expected)
            assert actual==wanted,(label,actual,wanted)
            for x,y in zip(actual["body"],wanted["body"]):
                for k in ("start","end","confidence"):
                    if x[k] is not None:assert struct.pack("!d",x[k])==struct.pack("!d",y[k]),(label,k,x,y)
            assert sum(g["word_count"] for g in actual["body"])==len(c["words"]),label
            groups+=len(actual["body"]);passed+=1
        print("PASS",passed,"exact original Rust/C synthetic semantic group cases;",groups,"positive marker group projections;",held,"explicit qualification holds",flush=True)

def main():
    assert len(sys.argv)==3 and sys.argv[1]=="--fixture-netns"
    links=json.loads(subprocess.check_output(["ip","-json","link","show"],text=True))
    assert [link["ifname"] for link in links]==["lo"]
    assert json.loads(subprocess.check_output(["ip","-json","route","show"],text=True))==[]
    driver=Path(sys.argv[2]).resolve()
    cases=[]
    def case(label,c,hold=False):cases.append((label,c,hold))
    case("empty",req([]))
    case("single oversized",req([word(0,32768,"A"*256)],1024,10))
    case("terminal singleton too short",req([word(0,200,"M!"),word(300,600,"N")]))
    case("single terminal long",req([word(0,1100,"M！"),word(1300,2000,"N")]))
    case("ascii join and punctuation",req([word(i*100,(i+1)*100,s) for i,s in enumerate(["A","B",",","C",".","D","?"])]))
    case("Unicode curly apostrophe ASCII-compatible",req([word(0,400,"A’B"),word(400,800,"C")]))
    case("literal space bypass ASCII special branch",req([word(0,400,"A "),word(400,800,",")]))
    case("tabs and trimmed punctuation branch",req([word(0,400,"\tA\u0085"),word(400,800,"\u3000,")]))
    case("Unicode NUL and combining/supplementary scalar",req([word(0,400,"甲\0😀"),word(400,800,"\u0301\u3000乙")]))
    case("all Rust whitespace exact collapse",req([word(0,400,"A\t\n\r\u000b\u000c\u0085\u00a0\u1680\u2000\u200a\u2028\u2029\u202f\u205f\u3000B")]))
    case("non-Rust whitespace stays",req([word(0,400,"A\u200bB\u001cC")]))
    case("overlap max end",req([word(100,800,"A"),word(100,200,"B"),word(150,400,"C")]))
    case("confidence absence and rounding",req([word(0,200,"A"),word(200,400,"B",1),word(400,600,"C",2),word(600,800,"D",3)]))
    for p in (-2048,-1,0,1,512,1023,1024,2048):
        case("confidence clamp "+str(p),req([word(0,100,"A",p)]))
    for gap in (460,461,462,716,717,718,1228,1229,1230):
        for d in (818,819,820,1126,1127,1536,7168):
            case("gap duration boundary "+repr((gap,d)),req([word(0,d,"A"),word(d+gap,d+gap+1,"B"),word(d+gap+45,d+gap+300,"C")],1024,10))
    for n in (15,16,17,23,24,25,26,64,256):
        case("word pressure cap "+str(n),req([word(i*50,i*50+100,"Z") for i in range(n)],30720,500))
    for terminal in (".","!","?","。","！","？",",","，",";","；",":","：","、","·","\u200b"):
        case("punctuation "+terminal,req([word(i*500,i*500+500,s) for i,s in enumerate(["甲","乙"+terminal,"丙","丁","戊"])]))
    case("ties and tiny adjacent merge",req([word(i*1024,i*1024+800,t) for i,t in enumerate(["AA","BB,","CC","DD,","EE","FF"])] ,3072,20))
    rng=random.Random(60)
    texts=["A","B?","C,","D;","\tE"," F ","G’","甲","乙。","丙、","丁\0😀","\u3000戊\u0085","Z"*64,"q"*256,"甲"*80,"x\u200by",":","!"]
    for i in range(450):
        words=[];at=0
        for _ in range(rng.randrange(0,70)):
            at+=rng.choice([0,1,10,200,460,461,716,717,1000,1228,1229,1800])
            words.append(word(at,at+rng.choice([1,100,200,819,820,1024,1536,3000]),rng.choice(texts),rng.choice([None,-2048,-1,0,1,13,512,1024,2048])))
        case("generated "+str(i),req(words,rng.choice([1024,2048,3072,8192,30720]),rng.choice([10,11,20,80,200,500])))
    for label,c in [
        ("unsorted",req([word(5,6,"A"),word(2,3,"B")])),
        ("zero extent",req([word(5,5,"A")])),
        ("negative start",req([word(-1,1,"A")])),
        ("blank",req([word(0,1,"\u0085")])),
        ("overlong marker",req([word(0,1,"X"*257)])),
        ("too many words",req([word(i,i+1,"X") for i in range(257)])),
        ("too high hard",req([],30721)),("too low hard",req([],1023)),
        ("too low maxchars",req([],1024,9)),("too high maxchars",req([],1024,501)),
        ("noninteger ticks",req([word(0,1.1,"X")])),
        ("out of envelope probability",req([word(0,1,"X",2049)])),
        ("outside end",req([word(0,67108865,"X")])),
        ("noninteger hard",req([],1.1)),
        ("wrong text",req([word(0,1,False)])),
        ("sequence word",req([[0,1,"A",None]])),
    ]:case(label,c,True)
    execute(driver,cases)

if __name__=="__main__":main()
