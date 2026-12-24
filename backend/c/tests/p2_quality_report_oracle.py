#!/usr/bin/env python3
"""Extracted original Rust P2 lexical report with wholly fictional cue/transcript data."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_p2_quality_report_fixture"
MISSING=object()
def extracted():
    src=(ROOT/"rust/src/media/dubbing.rs").read_text()
    core=src[src.index("fn reference_quality("):src.index("/// Apply at both initial archive assembly")]
    sub=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=sub[sub.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):sub.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    assert "issues.truncate(30)" in core and 'let overlap: f64 = segments' in core
    return "use serde_json::{Value,json};\nmod subtitles{use serde::{Deserialize,Serialize};\n"+cue+"}\n"+core+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic quality JSON invalid"})};
    let cues:Vec<subtitles::SubtitleCue>=serde_json::from_value(v["cues"].clone()).unwrap();
    json!({"status":200,"body":reference_quality(&v["rows"],&cues)})
}
fn main(){
    use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let rows:Vec<String>=serde_json::from_str(&s).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
'''
def same(x,y):
    if type(x) is not type(y):return False
    if isinstance(x,dict):return x.keys()==y.keys() and all(same(x[k],y[k]) for k in x)
    if isinstance(x,list):return len(x)==len(y) and all(same(a,b) for a,b in zip(x,y))
    if type(x) is float:return struct.pack("!d",x)==struct.pack("!d",y)
    return x==y
def cue(a=0,b=1000,text="甲"*20,**extra):
    return dict(start_ms=a,end_ms=b,text=text)|extra
def row(a=0,b=1,src="synthetic fictional example",text="甲"*20):
    return dict(start=a,end=b,src=src,text=text)
def req(rows,cues):
    return dict(rows=rows,cues=cues)
def report(status,issues,ref,target,coverage,count=None):
    return dict(status=status,method="timeline_lexical_v1",issues=issues,issue_count=len(issues) if count is None else count,
                reference_chars=ref,translated_chars=target,coverage=coverage)
def reason(name,**extra):return dict(reason=name)|extra

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(label,rows=None,cues=None,*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps(req(rows,cues if cues is not None else [cue()]),ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,known,held))
    missing=dict(status="needs_review",reason="missing_segment_transcripts")
    for x in (None,[],{},False,"synthetic"):case("missing segments "+repr(x),x,known=missing)
    case("basic passed synthetic", [row()], known=report("passed",[],20,20,1.0))
    case("two adjacent synthetic cues passed",[row(0,1),row(1,2)], [cue(0,1000),cue(1000,2000)],known=report("passed",[],40,40,1.0))
    case("zero reference Han",[row()], [cue(text="ASCII only")],known=report("needs_review",[reason("insufficient_global_coverage")],0,20,0.0))
    case("empty cues",[row()],[],known=report("needs_review",[reason("insufficient_global_coverage")],0,20,0.0))
    case("short exact 14 threshold",[row(text="甲"*6)],[cue(text="甲"*14)],
         known=report("needs_review",[reason("short_translation",start_ms=0.0,reference_chars=14.0,translated_chars=6),reason("insufficient_global_coverage")],14,6,1.0))
    case("half threshold exact no short",[row(text="甲"*7)],[cue(text="甲"*14)],
         known=report("needs_review",[reason("insufficient_global_coverage")],14,7,1.0))
    case("13 Han threshold no short",[row(text="甲"*2)],[cue(text="甲"*13)],
         known=report("needs_review",[reason("insufficient_global_coverage")],13,2,1.0))
    case("fractional expected overlap threshold",[row(0,0.7,text="甲"*6)],
         known=report("needs_review",[reason("short_translation",start_ms=0.0,reference_chars=14.0,translated_chars=6),reason("insufficient_global_coverage")],20,6,0.7))
    case("coverage .85 exact passed",[row(0,0.85)],known=report("passed",[],20,20,0.85))
    case("coverage just below .85",[row(0,0.849)],known=report("needs_review",[reason("insufficient_global_coverage")],20,20,0.849))
    case("uncovered threshold exact .4",[row(0,0.4)],known=report("needs_review",[reason("insufficient_global_coverage")],20,20,0.4))
    case("uncovered just below .4",[row(0,0.399)],
         known=report("needs_review",[reason("uncovered_subtitle_cue",start_ms=0),reason("insufficient_global_coverage")],20,20,0.399))
    case("uncovered count below eight", [row(2,3)],[cue(text="甲"*7)],
         known=report("needs_review",[reason("insufficient_global_coverage")],7,20,0.0))
    case("uncovered exact eight", [row(2,3)],[cue(text="甲"*8)],
         known=report("needs_review",[reason("uncovered_subtitle_cue",start_ms=0),reason("insufficient_global_coverage")],8,20,0.0))
    case("global .55 exact",[row(text="甲"*11)],known=report("passed",[],20,11,1.0))
    case("global .55 just under",[row(text="甲"*10)],known=report("needs_review",[reason("insufficient_global_coverage")],20,10,1.0))
    case("duplicate half overlap sum clamps",[row(0,0.5),row(0,0.5)],known=report("passed",[],20,40,1.0))
    case("overlap beyond cue clamps",[row(0,12)],known=report("passed",[],20,20,1.0))
    case("invalid transcript still overlaps",[row(src="")],
         known=report("needs_review",[reason("invalid_transcript",start_ms=0.0),reason("insufficient_global_coverage")],20,0,1.0))
    case("negative start invalid still overlaps",[row(-1,1)],
         known=report("needs_review",[reason("invalid_transcript",start_ms=-1000.0),reason("insufficient_global_coverage")],20,0,1.0))
    case("invalid row type defaults",[None],
         known=report("needs_review",[reason("invalid_transcript",start_ms=-1000.0),reason("uncovered_subtitle_cue",start_ms=0),reason("insufficient_global_coverage")],20,0,0.0))
    case("row typed numbers strings do not parse",[row("0","1")],
         known=report("needs_review",[reason("invalid_transcript",start_ms=-1000.0),reason("uncovered_subtitle_cue",start_ms=0),reason("insufficient_global_coverage")],20,0,0.0))
    case("source Unicode whitespace",[row(src="\u0085\u3000\u2028")],
         known=report("needs_review",[reason("invalid_transcript",start_ms=0.0),reason("insufficient_global_coverage")],20,0,1.0))
    case("NUL text nonblank",[row(src="\0",text="甲"*20)],known=report("passed",[],20,20,1.0))
    case("negative zero invalid issue exact",raw='{"rows":[{"start":-0.0,"end":1,"src":"","text":"甲"}],"cues":'+json.dumps([cue()],ensure_ascii=False)+'}')
    case("equal cue endpoints",[row()],[cue(0,0)],known=report("needs_review",[reason("uncovered_subtitle_cue",start_ms=0),reason("insufficient_global_coverage")],20,20,0.0))
    case("huge typed u64 cue",[row(0,18446744073709551615)],[cue(18446744073709551614,18446744073709551615)])
    lex="alpha beta gamma delta epsilon zeta eta theta"
    text="甲"*20+"\n"+lex
    case("lexical miss three hits of eight",[row(src="alpha beta gamma")],[cue(text=text)],
         known=report("needs_review",[reason("source_transcript_mismatch",start_ms=0.0,matched_words=3,reference_words=8)],20,20,1.0))
    case("lexical four hits of eight passes",[row(src="ALPHA beta gamma delta")],[cue(text=text)],known=report("passed",[],20,20,1.0))
    case("observed <3 bypass mismatch",[row(src="alpha beta")],[cue(text=text)],known=report("passed",[],20,20,1.0))
    case("duplicate observed words count threshold",[row(src="different different different")],[cue(text=text)],
         known=report("needs_review",[reason("source_transcript_mismatch",start_ms=0.0,matched_words=0,reference_words=8)],20,20,1.0))
    case("duplicate reference words count hits individually",[row(src="alpha beta gamma")],[cue(text="甲"*20+"\n"+"alpha "*8)],
         known=report("passed",[],20,20,1.0))
    case("reference same-line Han excludes words",[row(src="other sample words")],[cue(text="甲"*20+" "+lex)],known=report("passed",[],20,20,1.0))
    case("reference CRLF separates Han and words",[row(src="other sample words")],[cue(text="甲"*20+"\r\n"+lex)],
         known=report("needs_review",[reason("source_transcript_mismatch",start_ms=0.0,matched_words=0,reference_words=8)],20,20,1.0))
    case("standalone CR not separate reference line",[row(src="other sample words")],[cue(text="甲"*20+"\r"+lex)],known=report("passed",[],20,20,1.0))
    case("Unicode line separator not LF",[row(src="other sample words")],[cue(text="甲"*20+"\u2028"+lex)],known=report("passed",[],20,20,1.0))
    case("reference overlap .75 exact lexical mismatch",[row(0,0.75,src="other sample words")],[cue(text=text)],
         known=report("needs_review",[reason("source_transcript_mismatch",start_ms=0.0,matched_words=0,reference_words=8),reason("insufficient_global_coverage")],20,20,0.75))
    case("reference overlap below .75 no lexical issue",[row(0,0.749,src="other sample words")],[cue(text=text)],
         known=report("needs_review",[reason("insufficient_global_coverage")],20,20,0.749))
    case("ASCII word spans split at nonascii punctuation",[row(src="ALPHAébeta__gamma.delta")],[cue(text=text)],known=report("passed",[],20,20,1.0))
    case("two-character words excluded",[row(src="a ab CD xyz")],[cue(text="甲"*20+"\nAA bb CC dd EE ff gg hh")],known=report("passed",[],20,20,1.0))
    case("Han range inclusive supplementary excluded",[row(text="\u3400\u9fff\U00020000")],[cue(text="\u3400\u9fff\U00020000")],
         known=report("passed",[],2,2,1.0))
    case("Han range boundaries", [row(text="\u33ff\u3400\u9fff\ua000")],[cue(text="\u33ff\u3400\u9fff\ua000")],
         known=report("passed",[],2,2,1.0))
    case("optional cue fields ignored",[row()],[cue(secondary_text="unrelated synthetic",confidence=0.75)],known=report("passed",[],20,20,1.0))
    case("issue order short then lexical then coverage",[row(0,0.75,src="bad sample words",text="甲")],[cue(text=text)],
         known=report("needs_review",[reason("short_translation",start_ms=0.0,reference_chars=15.0,translated_chars=1),reason("source_transcript_mismatch",start_ms=0.0,matched_words=0,reference_words=8),reason("insufficient_global_coverage")],20,1,0.75))
    case("issue count before truncate",[row(src="") for _ in range(40)],known=report("needs_review",[reason("invalid_transcript",start_ms=0.0)]*30,20,0,1.0,41))
    rng=random.Random(56)
    texts=["甲"*1,"甲"*8,"甲"*14,"甲"*20,"甲"*31+"\n"+lex,"ASCII synthetic","甲\0"*15,"\u3400\u9fff\U00020000","甲"*10+"\r\nalpha alpha beta delta epsilon theta zeta eta"," \u3000"]
    sources=["synthetic phrase sample",lex,"alpha beta gamma","other other other","Alpha-éBeta-gamma-delta","\0"," \u0085","a b cd",""]
    for i in range(240):
        cues=[]
        for _ in range(rng.randrange(0,8)):
            a=rng.randrange(0,8000);b=a+rng.randrange(0,3000)
            cues.append(cue(a,b,rng.choice(texts)))
        rows=[]
        for _ in range(rng.randrange(0,8)):
            a=rng.randrange(-1000,8000);b=a+rng.randrange(-1000,3000)
            rows.append(row(a/1000,b/1000,rng.choice(sources),rng.choice(texts)))
        case("generated synthetic "+str(i),rows,cues)
    case("invalid JSON",raw='{"rows":')
    case("cue end underflow hold",[row()],[cue(10,1)],held=True)
    case("typed cue missing text hold",[row()],[{"start_ms":0,"end_ms":1}],held=True)
    case("typed cue fractional timing hold",[row()],[cue(0.1,1)],held=True)
    case("malformed cue optional confidence hold",[row()],[cue(confidence="bad")],held=True)
    case("row maximum hold",[row()]*513,[cue()],held=True)
    case("cue maximum hold",[row()],[cue()]*513,held=True)
    case("one synthetic text bound",[row(text="x"*8193)],[cue()],held=True)
    case("whole synthetic text bound",[row(src="x"*8192,text="x"*8192) for _ in range(5)],[cue()],held=True)
    case("raw exponent hold",raw='{"rows":[{"start":1e-3,"end":1,"src":"fake","text":"fake"}],"cues":[]}',held=True)
    case("raw long decimal hold",raw='{"rows":[{"start":0.1234567890123456,"end":1,"src":"fake","text":"fake"}],"cues":[]}',held=True)
    case("depth limit hold",raw='{"rows":[],"cues":[],"ignored":'+'['*128+'0'+']'*128+'}',held=True)
    case("node limit hold",raw=json.dumps({"rows":[],"cues":[],"ignored":[0]*200001}),held=True)
    case("input byte hold",raw=json.dumps({"rows":[],"cues":[],"ignored":"x"*(4*1024*1024)}),held=True)
    with tempfile.TemporaryDirectory(prefix="vr-p2-quality-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-p2-quality-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-p2-quality-oracle"
        passed=held=0
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"]);held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:assert same(actual["body"],known),(label,actual["body"],known)
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic P2 timeline lexical diagnostics;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
