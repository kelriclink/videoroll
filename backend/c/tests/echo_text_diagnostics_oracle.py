#!/usr/bin/env python3
"""Original Rust fictional predecoded Index-Echo text diagnostic bodies."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_echo_text_diagnostics_fixture"
MISSING=object()
def extracted():
    src=(ROOT/"rust/src/media/dubbing.rs").read_text()
    failure=src[src.index("fn echo_failure_category("):src.index("fn echo_log_failed(")]
    fail_body=failure[failure.index("    for (marker, label) in ["):]
    fallback=src[src.index("fn echo_log_failed("):src.index("fn echo_log_progress(")]
    progress=src[src.index("fn echo_log_progress("):src.index("// P1's display SRT")]
    progress_body=progress[progress.index('    let mut phase = "preparing";'):]
    assert "log.read_at" in failure and "log.read_at" in progress and "String::from_utf8_lossy" in progress
    assert "std::fs" not in fail_body+fallback+progress_body
    # Only bypass file acquisition/decoding: supplied fictional string is
    # the predecoded input to the exact original text computation.
    return "use serde_json::{Value,json};\ntype AppResult<T>=Result<T,()>;\nfn echo_failure_category(text:&str)->AppResult<&'static str>{\n"+fail_body+fallback+"fn echo_log_progress(text:&str)->AppResult<Value>{\n"+progress_body+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic echo text JSON invalid"})};
    let tail=v["tail"].as_str().unwrap();
    let full=v["full"].as_str().unwrap();
    json!({"status":200,"body":{"progress":echo_log_progress(tail).unwrap(),"failure_category":echo_failure_category(tail).unwrap(),"fallback_marker":echo_log_failed(full)}})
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
def view(phase="preparing",progress=5.0,completed=None,total=None,category="pipeline_failed",failed=False):
    return dict(progress=dict(engine="index-echo",current_stage=phase,segments_completed=completed,segments_total=total,
                              stages=[dict(name=phase,status="running",progress=progress)]),
                failure_category=category,fallback_marker=failed)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(label,tail="",full="",*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps({"tail":tail,"full":full},ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,known,held))
    case("empty preparing",known=view())
    case("ordinary fictional text ignored","synthetic example","other synthetic",known=view())
    case("original progress and token marker","[2/6] synthetic\n      [3/20] synthetic\nVIDEOROLL_ECHO_ERROR token_limit",known=view("tts",20.5,3,20,"token_limit"))
    case("merge audio prefix","[5/6]synthetic",known=view("merge_audio",85.0))
    case("merge video prefix","[6/6]synthetic",known=view("merge_video",99.0))
    case("merge preserves previous counts","      [3/20]\n[5/6]\n[6/6]",known=view("merge_video",99.0,3,20))
    case("last phase can regress","[6/6]\n      [1/2]",known=view("tts",45.0,1,2))
    case("last merge can regress","[6/6]\n[5/6]",known=view("merge_audio",85.0))
    case("malformed later line not reset","      [3/20]\n      [bad/1]",known=view("tts",20.5,3,20))
    case("exact six spaces before stage fraction","      [5/6]",known=view("tts",10.0+70.0*5/6,5,6))
    for prefix in (""," ","     ","       ","\t     ","\u3000     ","\u0085      ","\v      ","\t","      \t","      \u3000"):
        case("wrong exact prefix "+repr(prefix),prefix+"[1/2]",known=view())
    case("unindented [5/6] takes merge branch","[5/6]",known=view("merge_audio",85.0))
    case("unindented [05/6] is not merge","[05/6]",known=view())
    case("indented merge interpreted fraction","      [6/6]",known=view("tts",80.0,6,6))
    for token in ("1/2","1 /2","1/ 2"," 1/2","1/2 ","1/2/3","1//2","1/2\0","1/2é","/2","1/","1e/2",".5/2","1./2","+1/+2","-0/1",
                  "-1/2","-1.5/2","-2/-1","1/-2","1/0","1/-0","3/2","0/1","1/NaN","NaN/1","nan/1","-NaN/1",
                  "Inf/Inf","-Inf/1","1/Inf","Inf/1","Infinity/Infinity","-Infinity/+Infinity","1/-Inf","1/+iNfInItY"):
        case("fraction grammar "+repr(token),"      ["+token+"] synthetic")
    case("negative count permitted","      [-1/2]",known=view("tts",-25.0,-1,2))
    case("fractional counts truncate","      [-1.5/2.5]",known=view("tts",-32.0,-1,2))
    case("zero numerator allowed","      [0/1]",known=view("tts",10.0,0,1))
    case("negative zero numerator","      [-0/1]",known=view("tts",10.0,0,1))
    case("decimal leading trailing dot","      [.5/2.]",known=view("tts",27.5,0,2))
    case("finite numerator over infinite total","      [1/Inf]",known=view("tts",10.0,1,2147483647))
    case("positive infinity over infinity null progress","      [Inf/Inf]",known=view("tts",None,2147483647,2147483647))
    case("negative infinity saturates","      [-Inf/1]",known=view("tts",None,-2147483648,1))
    case("NaN ignored","      [NaN/1]",known=view())
    case("positive count saturates","      [2147483648/2147483649]")
    case("negative count saturates","      [-2147483649/1]",known=view("tts",10.0+70.0*-2147483649,-2147483648,1))
    case("count max exactly","      [2147483647/2147483647]",known=view("tts",80.0,2147483647,2147483647))
    case("count min exactly","      [-2147483648/1]",known=view("tts",10.0+70.0*-2147483648,-2147483648,1))
    case("small positive total casts zero","      [.25/.5]",known=view("tts",45.0,0,0))
    case("missing close bracket","      [1/2",known=view())
    case("first closing bracket wins","      [1/2] [9/9]",known=view("tts",45.0,1,2))
    case("CRLF exact lines","[6/6]\r\n      [1/2]\r\n",known=view("tts",45.0,1,2))
    case("standalone CR not line break","[5/6]\r[6/6]",known=view("merge_audio",85.0))
    case("Unicode line separator not line break","[5/6]\u2028[6/6]",known=view("merge_audio",85.0))
    case("replacement scalar before line prefix ignored","�      [1/2]",known=view())
    case("NUL before line prefix ignored","\0      [1/2]",known=view())
    case("NUL after bracket not relevant","      [1/2]\0合成",known=view("tts",45.0,1,2))
    markers=["token_limit","alignment_overflow","separation_failed","segment_validation"]
    for m in markers:
        case("marker category "+m,"fake VIDEOROLL_ECHO_ERROR "+m+" suffix",known=view(category=m))
        case("marker case variant "+m,"VIDEOROLL_ECHO_ERROR "+m.upper(),known=view())
    for a in markers:
        for b in markers:
            expected=markers[min(markers.index(a),markers.index(b))]
            case("marker priority "+a+" "+b,"VIDEOROLL_ECHO_ERROR "+a+"\nVIDEOROLL_ECHO_ERROR "+b,known=view(category=expected))
    case("marker prefix substring","VIDEOROLL_ECHO_ERROR token_limited",known=view(category="token_limit"))
    case("NUL doesn't truncate marker","fake\0VIDEOROLL_ECHO_ERROR segment_validation",known=view(category="segment_validation"))
    for m in ("FAILED,","fell back to original voice","text-only response","vocal separation unavailable"):
        case("fallback exact "+m,"[6/6]","synthetic\0 "+m+" end",known=view("merge_video",99.0,failed=True))
        case("fallback case sensitive "+m,"",m.upper() if m!="FAILED," else m.lower(),known=view())
    case("fallback marker only tail ignored","FAILED,","separate full synthetic",known=view())
    case("category marker only full ignored","","VIDEOROLL_ECHO_ERROR token_limit",known=view())
    case("near miss markers","","FAILED text-only  response fell back to original Voice vocal separation  unavailable",known=view())
    case("both independent category/fallback and success-looking text","[6/6]\nVIDEOROLL_ECHO_ERROR alignment_overflow","FAILED,",known=view("merge_video",99.0,category="alignment_overflow",failed=True))
    rng=random.Random(58)
    nums=["0","1","2","3","5","20","0.5","-1","-0","-2.5","+1","1.","NaN","Inf","-Inf","bad","1e"," 1"]
    for i in range(260):
        lines=[]
        for _ in range(rng.randrange(0,12)):
            if rng.randrange(4):
                prefix=rng.choice(["      [","      [","      [","[","       [","\t[","�      ["])
                lines.append(prefix+rng.choice(nums)+"/"+rng.choice(nums)+rng.choice(["]"," ]","]\0",""]))
            else:lines.append(rng.choice(["[5/6] synthetic","[6/6] synthetic","[2/6] synthetic","VIDEOROLL_ECHO_ERROR "+rng.choice(markers),"fictional"]))
        delim=rng.choice(["\n","\r\n","\r","\u2028"])
        case("generated fictional "+str(i),delim.join(lines),rng.choice(["synthetic","FAILED,","text-only response","VIDEOROLL_ECHO_ERROR "+rng.choice(markers),""]))
    case("exact decoded tail cap","x"*65536,"",known=view())
    case("exact full diagnostic cap","","x"*65536,known=view())
    case("exact Unicode byte cap","合"*21845+"x","",known=view())
    case("raw duplicate wrapper last",raw='{"tail":"[6/6]","tail":"      [1/2]","full":"FAILED,","full":""}',known=view("tts",45.0,1,2))
    case("invalid JSON",raw='{"tail":')
    case("valid exponent hold","      [1e0/2]",held=True)
    case("exponent total hold","      [1/2e0]",held=True)
    case("valid exponents with malformed other component skipped","      [bad/2e0]",known=view())
    case("long valid decimal hold","      [0.1234567890123456/1]",held=True)
    case("long valid integer hold","      [1/1234567890123456]",held=True)
    case("decoded tail byte limit","x"*65537,"",held=True)
    case("full diagnostic byte limit","","x"*65537,held=True)
    case("decoded Unicode bytes over limit","合"*21846,"",held=True)
    case("unknown wrapper key hold",raw='{"tail":"","full":"","other":1}',held=True)
    case("missing typed full hold",raw='{"tail":""}',held=True)
    case("wrong typed tail hold",raw='{"tail":[],"full":""}',held=True)
    case("input cap hold","x"*(1024*1024),"",held=True)
    with tempfile.TemporaryDirectory(prefix="vr-echo-text-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-echo-text-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-echo-text-oracle"
        passed=held=0
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"]);held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:assert same(actual["body"],known),(label,actual["body"],known)
            passed+=1
        print("PASS",passed,"exact original Rust/C fictional predecoded Echo text progress and failure diagnostics;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
