#!/usr/bin/env python3
"""Original Rust native progress / progress sample and typed display-bind projection."""
import argparse
import copy
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_dubbing_progress_projection_fixture"
MISSING=object()
def extracted():
    src=(ROOT/"rust/src/media/dubbing.rs").read_text()
    core=src[src.index("fn native_progress("):src.index("async fn save_progress(")]
    function=src[src.index("async fn save_progress("):src.index("// Progress is observational")]
    prep=function[function.index("    let (phase, progress) = native_progress(value);"):function.index("    let rows=sqlx::query")]
    assert '.bind(value["segments_completed"].as_i64().map(|v|v as i32))' in function
    assert '.bind(value["segments_total"].as_i64().map(|v|v as i32))' in function
    assert '.bind(value["cpu_ready"].as_bool()==Some(true))' in function
    assert "db" not in prep and "job" not in prep
    return "use serde_json::{Value,json};\n"+core+"fn display_bind(value:&Value,attempt:i32)->Value{\n"+prep+r'''
    json!({"phase":phase,"progress":progress as i32,"stage":stage,"engine":engine,"attempt":attempt,
        "segments_completed":value["segments_completed"].as_i64().map(|v|v as i32),
        "segments_total":value["segments_total"].as_i64().map(|v|v as i32),
        "stage_progress":stage_progress,"message":message,"cpu_ready":value["cpu_ready"].as_bool()==Some(true)})
}
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic progress JSON invalid"})};
    let value=&v["value"];
    let attempt=v["attempt"].as_i64().unwrap() as i32;
    json!({"status":200,"body":{"native":native_progress(value),"sample":progress_sample(value),"bind":display_bind(value,attempt)}})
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
def req(value,attempt=2):return dict(value=value,attempt=attempt)
def row(name="tts",status="running",progress=50,**extra):
    return dict(name=name,status=status,progress=progress)|extra

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(label,value=None,attempt=2,*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps(req(value,attempt),ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,known,held))
    def default(attempt=2):
        return dict(native=["preparing",1],sample=[["preparing",1],None,None,None,None,None,None,None],
                    bind=dict(phase="preparing",progress=1,stage="",engine="youdub",attempt=attempt,segments_completed=None,
                              segments_total=None,stage_progress=None,message=None,cpu_ready=False))
    for v in (None,False,1,"synthetic",[],{},{"stages":False}):
        case("default "+repr(v),v,known=default())
    case("missing value default",raw='{"attempt":2}',known=default())
    status=dict(current_stage="tts",stages=[row("download","succeeded",100),row("tts","running",50),row("merge_video","queued",0)])
    case("original 48 progress",status,known=dict(native=["synthesizing",48],
         sample=[["synthesizing",48],"tts",None,None,None,None,50,None],
         bind=dict(phase="synthesizing",progress=48,stage="tts",engine="youdub",attempt=2,segments_completed=None,
                   segments_total=None,stage_progress=50,message=None,cpu_ready=False)))
    case("original waiting_gpu maps preparing",dict(current_stage="waiting_gpu",stages=[]),
         known=default()|dict(sample=[["preparing",1],"waiting_gpu",None,None,None,None,None,None],
                            bind=default()["bind"]|{"stage":"waiting_gpu"}))
    for stage,phase in (("tts","synthesizing"),("waiting_demucs","waiting_gpu"),("waiting_voxcpm","waiting_gpu"),
                        ("waiting_merge_audio","waiting_cpu"),("merge_audio","aligning"),("split_audio","aligning"),
                        ("merge_video","mixing"),("render_video","rendering"),("loading_model","preparing"),
                        ("waiting_gpu","preparing"),("TTS","preparing"),("","preparing"),("tts\0","preparing")):
        case("phase map "+repr(stage),dict(current_stage=stage,stages=[row(stage)]),
             known=MISSING)
    for val in (-100,0,.125,1,10.5,50,50.25,100,200,18446744073709551615,-9223372036854775808,
                None,False,"50",{},[]):
        case("numeric partial "+repr(val),dict(current_stage="tts",stages=[row(progress=val)]))
    case("terminal first, native skips terminal sample/bind use first",dict(current_stage="tts",stages=[
         row("tts","succeeded",100,message="first"),row("tts","running",20,message="second")]))
    case("missing first partial blocks later",dict(current_stage="tts",stages=[{"name":"tts","status":"running"},row(progress=75)]))
    case("skipped counts even unrelated",dict(current_stage="tts",stages=[row("other","skipped",0),row(progress=50)]))
    case("terminal statuses case-sensitive",dict(current_stage="tts",stages=[row("other","Succeeded",100),row("tts","Skipped",90)]))
    case("generic row values count slots",dict(current_stage="tts",stages=[None,False,1,[],{},row(progress=75)]))
    for n in (0,1,63,64,65,100,1024):
        case("row count clamp "+str(n),dict(current_stage="tts",stages=[row(str(i),"succeeded",100) for i in range(n)]))
    case("partial beyond 64 denominator clamps",dict(current_stage="tts",stages=[row("x","queued",0)]*64+[row(progress=100)]))
    case("completed above64 and partial clamps",dict(current_stage="tts",stages=[row("x","succeeded",100)]*65+[row(progress=100)]))
    for stage,rows in ((None,[{"progress":17,"message":"missing name"},row(None,progress=88)]),
                       (None,[None,row(None,progress=88)]),
                       (5,[row(5.0,progress=25),row(5,progress=55)]),
                       (5.0,[row(5,progress=25),row(5.0,progress=55)]),
                       (False,[row(0,progress=11),row(False,progress=12)]),
                       ([1,"x",None],[row([1.0,"x",None],progress=22),row([1,"x",None],progress=33)]),
                       ({"a":1,"b":2},[row({"b":2,"a":1},progress=40)]),
                       ({"a":None},[row({},progress=13),row({"a":None},progress=29)]),
                       ({"x\0":1," nested":[2,{"k":"v"}]},[row({" nested":[2,{"k":"v"}],"x\0":1},progress=45)])):
        case("generic sample Value equality "+repr(stage),dict(current_stage=stage,stages=rows))
    case("raw missing vs empty string native matching",dict(stages=[row("",progress=78),{"progress":15,"message":"null sample row"}]))
    case("raw nonstring stage sample vs empty native",dict(current_stage=7,stages=[row("",progress=44),row(7,progress=66)]))
    case("float signed zero equality for sample",dict(current_stage=-0.0,stages=[row(0.0,progress=41),row(-0.0,progress=44)]))
    long_stage="合😀\0"+"x"*70
    truncated=long_stage[:64]
    long_message="文😀\0"*120
    case("scalar trunc stage changes bind row",dict(current_stage=long_stage,engine="示例\0",
         stages=[row(long_stage,progress=80,message="full"),row(truncated,progress=120,message=long_message)],
         segments_completed=4294967297,segments_total=-4294967297,cpu_ready=True))
    case("message boundary exactly300 scalars",dict(current_stage="tts",stages=[row(message="😀"*300)]))
    case("message boundary over300 scalars",dict(current_stage="tts",stages=[row(message="😀"*301)]))
    for seg in (None,False,"1",1.0,1,-1,2147483647,2147483648,-2147483649,
                4294967295,4294967296,4294967297,-4294967297,9223372036854775807,
                -9223372036854775808,9223372036854775808,18446744073709551615,{},[]):
        case("segment typed wrap "+repr(seg),dict(current_stage="tts",segments_completed=seg,segments_total=seg,stages=[row()]))
    for v in (-2147483648,-1,0,2147483647):
        case("typed attempt "+str(v),{},v,known=default(v))
    for engine,cpu in ((None,None),("",False),("fictional\0",True),(3,1),({"x":1},[]),("echo",False)):
        case("engine and cpu types "+repr((engine,cpu)),dict(engine=engine,cpu_ready=cpu))
    sample0=dict(current_stage="tts",stages=[row(progress=50,message="fictional",elapsed_seconds=1)])
    sample1=copy.deepcopy(sample0);sample1["stages"][0]["elapsed_seconds"]=11
    sample2=copy.deepcopy(sample1);sample2["stages"][0]["progress"]=51
    sample3=copy.deepcopy(sample0);sample3["cpu_ready"]=True
    for i,v in enumerate((sample0,sample1,sample2,sample3)):case("original sample change "+str(i),v)
    case("duplicate stored Value last key",raw='{"attempt":2,"value":{"current_stage":{"a":0,"a":1},"stages":[{"name":{"a":1},"progress":{"k":0,"k":2}}],"engine":{"x\\u0000":1,"x\\u0000":2}}}')
    case("object key existence distinguishes null",dict(current_stage={"name":None},stages=[row({},progress=12),row({"name":None},progress=88)]))
    rng=random.Random(57)
    names=["tts","waiting_demucs","merge_audio","render_video","mixing","",None,False,1,{"x":1},[1,2],"合😀\0"]
    statuses=["succeeded","skipped","running","queued","failed",None,False]
    percents=[None,-2,0,0.125,1,25,50.5,99.9,100,102,"100",False,{"x":1},[2]]
    for i in range(280):
        stage=rng.choice(names);rows=[]
        for j in range(rng.randrange(0,10)):
            rows.append(row(rng.choice(names),rng.choice(statuses),rng.choice(percents),
                            message=rng.choice([None,"synthetic",False,{"x":[1,2]},"合😀\0"])))
        value=dict(current_stage=stage,stages=rows,engine=rng.choice(["youdub","index-echo",None,False]),
                   segments_completed=rng.choice([None,1,4294967297,-1,1.0,False]),segments_total=rng.choice([1,None,18446744073709551615]),
                   cpu_ready=rng.choice([True,False,1,None]))
        case("generated synthetic "+str(i),value,rng.randrange(-2147483648,2147483648))
    case("invalid JSON",raw='{"value":')
    case("attempt out of i32 hold",{},2147483648,held=True)
    case("attempt decimal hold",{},1.0,held=True)
    case("raw integer negative zero hold",raw='{"attempt":2,"value":{"current_stage":-0}}',held=True)
    case("raw exponent hold",raw='{"attempt":2,"value":{"stages":[{"progress":1e2}]}}',held=True)
    case("raw long decimal hold",raw='{"attempt":2,"value":{"stages":[{"progress":1.234567890123456}]}}',held=True)
    case("object key count hold",{"engine":{str(i):i for i in range(129)}},held=True)
    case("array row count hold",{"stages":[{}]*1025},held=True)
    case("string length hold",{"engine":"x"*8193},held=True)
    case("text total bound hold",{"stages":[row(message="x"*8192) for _ in range(17)]},held=True)
    case("depth bound hold",raw='{"attempt":2,"value":{"engine":'+'['*35+'0'+']'*35+'}}',held=True)
    case("node bound hold",{"engine":[[0]*1000]*20},held=True)
    case("input cap hold",{"engine":"x"*(1024*1024)},held=True)
    with tempfile.TemporaryDirectory(prefix="vr-dubbing-progress-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-dubbing-progress-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-dubbing-progress-oracle"
        passed=held=0;sample_results={}
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"]);held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:assert same(actual["body"],known),(label,actual["body"],known)
            if label.startswith("original sample change"):sample_results[label]=actual["body"]["sample"]
            passed+=1
        assert same(sample_results["original sample change 0"],sample_results["original sample change 1"])
        assert not same(sample_results["original sample change 0"],sample_results["original sample change 2"])
        assert not same(sample_results["original sample change 0"],sample_results["original sample change 3"])
        print("PASS",passed,"exact original Rust/C fictional dubbing progress/sample/bind cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
