#!/usr/bin/env python3
"""Original Rust fictional local render policy display and typed codec/profile projection."""
import argparse
import copy
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_local_render_policy_fixture"
MISSING=object()
def extracted():
    media=ROOT/"rust/src/media"
    devices=(media/"render_devices.rs").read_text()
    core=devices[devices.index("#[derive(Debug, Clone, Serialize, Deserialize)]"):devices.index("async fn load(")]
    ff=(media/"ffmpeg.rs").read_text()
    profile=ff[ff.index("#[derive(Debug, Clone, Deserialize, Serialize)]\n#[serde(default)]\npub struct RenderProfile"):ff.index("pub async fn profile(")]
    overlay=ff[ff.index("fn device_profile("):ff.index("async fn acquire_candidate(")]
    hw=(media/"hardware_admission.rs").read_text()
    capacity=hw[hw.index("pub(crate) fn render_capacity()"):hw.index("fn render_lane_path(")]
    old='std::env::var("VIDEOROLL_V2_RENDER_SLOTS").ok()'
    assert capacity.count(old)==1
    capacity=capacity.replace("pub(crate) fn render_capacity()","fn virtual_capacity(raw:Option<&str>)").replace(old,"raw.map(str::to_owned)")
    assert "std::env" not in capacity and "unwrap_or(1).clamp(1,6)" in capacity
    assert "normalized_codec" in core and "p.quality.is_some()" in overlay
    return r'''use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
'''+core+profile+overlay.replace("devices::DeviceProfile","DeviceProfile")+capacity+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic local policy JSON invalid"})};
    let body=match v["op"].as_str().unwrap(){
        "policy_get"=>{
            // Supplied fictional row stands in for the already-returned load row.
            // This retains exact original stored Value decoding and validation.
            let row=&v["row"];
            let existing=if row.is_null(){None}else{
                let parsed:LocalDeviceProfiles=match serde_json::from_value(row["profiles"].clone()){
                    Ok(p)=>p,Err(_)=>return json!({"status":400,"detail":"stored render device policy is invalid"})
                };
                if let Err(AppError::Invalid(detail))=parsed.validate(){return json!({"status":400,"detail":detail});}
                Some((parsed,row["version"].as_i64().unwrap() as i32))
            };
            let configured=existing.is_some();
            let (profiles,version)=existing.unwrap_or((LocalDeviceProfiles::default(),0));
            json!(PolicyView{version,configured,profiles,node_capacity:virtual_capacity(v["capacity_text"].as_str())})
        }
        "choose_codec"=>{
            let p:DeviceProfile=serde_json::from_value(v["device"].clone()).unwrap();
            json!(choose_codec(v["task_codec"].as_str().unwrap(),&p,v["override_allowed"].as_bool().unwrap(),v["nvidia"].as_bool().unwrap()))
        }
        "device_profile"=>{
            let base:RenderProfile=serde_json::from_value(v["base"].clone()).unwrap();
            let p:DeviceProfile=serde_json::from_value(v["device"].clone()).unwrap();
            json!(device_profile(&base,&p,v["selected_codec"].as_str().unwrap()))
        }
        _=>unreachable!()
    };
    json!({"status":200,"body":body})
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
    return x==y

def device(nv=False,**kw):
    d=dict(enabled=True,slots=1 if nv else 2,codec="h264" if nv else "av1",quality=23 if nv else None,
           preset="p5" if nv else None,rate_control="cqp" if nv else "auto",bitrate_kbps=None,bit_depth=None)
    d.update(kw);return d
def policy(**kw):
    p=dict(intel=device(),nvidia=device(True),allow_device_codec=False,software_fallback=True,nvidia_uuid=None,nvidia_min_free_mib=8192)
    p.update(kw);return p
def get(p=MISSING,version=7,capacity=None):
    return dict(op="policy_get",row=None if p is MISSING else dict(profiles=p,version=version),capacity_text=capacity)
def choose(task,p,override,nvidia):
    return dict(op="choose_codec",task_codec=task,device=p,override_allowed=override,nvidia=nvidia)
def overlay(base,p,selected):
    return dict(op="device_profile",base=base,device=p,selected_codec=selected)
def profile_default():
    return dict(burn_in=True,soft_sub=False,video_codec="h264",use_intel_gpu=False,video_crf=None,video_preset=None,
                rate_control=None,bitrate_kbps=None,ass_style="clean_white")

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",action="store_true",required=True)
    parser.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(name,value=None,*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
        cases.append((name,raw,known,held))
    def view(p=None,version=0,capacity=1):
        return dict(version=version,configured=p is not None,profiles=policy() if p is None else p,node_capacity=capacity)
    case("absent original default",get(),known=view())
    case("missing row and capacity defaults",{"op":"policy_get"},known=view())
    case("present original default",get(policy()),known=view(policy(),7))
    for cap,n in ((None,1),("",1),("bad",1),(" 3",1),("3 ",1),("3\0",1),("1",1),("0",1),("-5",1),("-0",1),
                  ("+3",3),("0004",4),("6",6),("7",6),("9223372036854775807",6),("9223372036854775808",1),
                  ("-9223372036854775808",1),("-9223372036854775809",1),("1.0",1),("３",1)):
        case("capacity raw "+repr(cap),get(capacity=cap),known=view(capacity=n))
    for version in (-2147483648,-1,0,2147483647):
        case("typed stored version "+str(version),get(policy(),version),known=view(policy(),version))
    p=policy(nvidia=device(True,slots=3,codec="hevc",bit_depth=10))
    case("original Main10 three slots",get(p),known=view(p,7))
    legacy=copy.deepcopy(p);del legacy["nvidia"]["bit_depth"]
    filled=copy.deepcopy(p);filled["nvidia"]["bit_depth"]=None
    case("original legacy missing bit_depth",get(legacy),known=view(filled,7))
    old=policy()
    for field in ("quality","preset","bitrate_kbps","bit_depth"):del old["intel"][field]
    del old["nvidia_uuid"]
    case("all optional absent normalizes null",get(old),known=view(policy(),7))
    case("disabled profiles still valid typed",get(policy(intel=device(enabled=False),nvidia=device(True,enabled=False))))
    invalid={"detail":"stored render device policy is invalid"}
    for bad in (None,False,1,"",{},{"intel":device()}):
        case("malformed stored shape "+repr(bad),get(bad),known=invalid)
    for field in ("intel","nvidia","allow_device_codec","software_fallback","nvidia_min_free_mib"):
        p=policy();del p[field];case("missing top required "+field,get(p),known=invalid)
    case("unknown top field",get(policy(unexpected=1)),known=invalid)
    for field in ("enabled","slots","codec","rate_control"):
        p=policy();del p["intel"][field];case("missing device required "+field,get(p),known=invalid)
    case("unknown device field",get(policy(intel=device(extra="x"))),known=invalid)
    for k,values in (("enabled",(None,0,"true")),("slots",(None,-1,1.0,"1",False)),
                     ("codec",(None,1,False)),("quality",(-1,256,1.0,"2",False)),("preset",(1,False,{})),
                     ("bitrate_kbps",(-1,4294967296,"100",1.0)),("bit_depth",(-1,256,"8",8.0)),("rate_control",(None,False))):
        for v in values:case("typed invalid "+k+repr(v),get(policy(intel=device(**{k:v}))),known=invalid)
    for k,values in (("allow_device_codec",(None,0,"false")),("software_fallback",(0,None,"yes")),
                     ("nvidia_min_free_mib",(-1,None,8192.0,"8192")),("nvidia_uuid",(1,False,{}))):
        for v in values:case("typed top invalid "+k+repr(v),get(policy(**{k:v})),known=invalid)
    intel_err={"detail":"invalid intel render profile"};nv_err={"detail":"invalid nvidia render profile"}
    uuid_err={"detail":"invalid NVIDIA UUID or reserved memory"}
    case("validation precedence intel",get(policy(intel=device(slots=0),nvidia=device(True,codec="av1"),nvidia_min_free_mib=0)),known=intel_err)
    case("validation precedence nvidia",get(policy(nvidia=device(True,codec="av1"),nvidia_min_free_mib=0)),known=nv_err)
    case("disabled invalid still fails",get(policy(intel=device(enabled=False,slots=0))),known=intel_err)
    case("invalid Nvidia 10-bit h264",get(policy(nvidia=device(True,codec="h264",bit_depth=10))),known=nv_err)
    case("invalid Nvidia HEVC 12-bit",get(policy(nvidia=device(True,codec="hevc",bit_depth=12))),known=nv_err)
    case("valid Nvidia HEVC alias 10-bit",get(policy(nvidia=device(True,codec="h265",bit_depth=10))))
    case("valid Nvidia task 10-bit",get(policy(nvidia=device(True,codec="task",bit_depth=10))))
    case("no Intel bit depth setting",get(policy(intel=device(bit_depth=8))),known=intel_err)
    for nv in (False,True):
        key="nvidia" if nv else "intel"
        for codec in ("task","av1","h264","avc","hevc","h265","AV1","H264","task ","","合成"):
            for depth in (None,8,10,12):
                case("codec/depth "+repr((nv,codec,depth)),get(policy(**{key:device(nv,codec=codec,bit_depth=depth)})))
        for preset in (None,"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo",
                       "0","13","14","255","256","+13","00013","-0"," 13","13 ","P1","p0","p1","p7","p8","p5\0",""):
            case("preset "+repr((nv,preset)),get(policy(**{key:device(nv,preset=preset)})))
        for slots,q in ((0,None),(1,0),(3,51),(4,23),(18446744073709551615,23),(2,52),(2,63),(2,64),(2,255)):
            case("slot and quality "+repr((nv,slots,q)),get(policy(**{key:device(nv,slots=slots,quality=q)})))
        for rate in ("auto","cqp","vbr","cbr","AUTO","bad",""):
            for kbps in (None,0,99,100,120000,120001,4294967295):
                case("rate and bitrate "+repr((nv,rate,kbps)),get(policy(**{key:device(nv,rate_control=rate,bitrate_kbps=kbps)})))
    for uid in (None,"GPU-a","GPU--","GPU-fF-0","GPU-"+"a"*60,"GPU-"+"a"*61,"GPU-","gpu-a","GPU-g","GPU-合","GPU-a\0","GPU-a ",""," GPU-a"):
        for mem in (1023,1024,8192,32768,32769):
            case("fictional lexical id & memory "+repr((uid,mem)),get(policy(nvidia_uuid=uid,nvidia_min_free_mib=mem)))
    case("original pinned NVENC AV1 excluded",choose("av1",device(True),False,True),known=None)
    case("original override NVENC h264",choose("av1",device(True),True,True),known="h264")
    case("original pinned Intel h264",choose("h264",device(),False,False),known="h264")
    case("original Intel AV1 preference",choose("h264",device(),True,False),known="av1")
    for task in ("av1","h264","avc","hevc","h265","AV1","bad",""):
        for pref in ("task","av1","h264","avc","hevc","h265","H264","bad"):
            for override in (False,True):
                for nv in (False,True):
                    case("codec choice "+repr((task,pref,override,nv)),choose(task,device(nv,codec=pref,enabled=False),override,nv))
    case("codec choice typed invalid hold",choose("av1",{"codec":"av1"},True,False),held=True)
    base=profile_default()|dict(burn_in=False,soft_sub=True,video_codec="av1",use_intel_gpu=True,video_crf=33,video_preset="slow",
                                rate_control="cbr",bitrate_kbps=4000,ass_style="合成\0")
    case("overlay optional quality/preset retain, rate and bitrate replace",overlay(base,device(), "h264"),
         known=base|dict(video_codec="h264",rate_control="auto",bitrate_kbps=None))
    case("overlay explicit values replace",overlay(base,device(True,quality=0,preset="p1",rate_control="vbr",bitrate_kbps=5000),"hevc"),
         known=base|dict(video_codec="hevc",video_crf=0,video_preset="p1",rate_control="vbr",bitrate_kbps=5000))
    case("base exact defaults",overlay({},device(),"av1"),known=profile_default()|{"video_codec":"av1","rate_control":"auto"})
    case("base unknown ignored, optional string empty retained",overlay({"ignored":True},device(preset=""),"synthetic"),
         known=profile_default()|{"video_codec":"synthetic","video_preset":"","rate_control":"auto"})
    case("base invalid typed hold",overlay({"burn_in":None},device(),"av1"),held=True)
    rng=random.Random(55)
    for i in range(150):
        p=policy(intel=device(slots=rng.choice([1,2,3,4]),codec=rng.choice(["task","av1","h265","bad"]),
                              quality=rng.choice([None,0,63,64]),preset=rng.choice([None,"+13","p5","slow"])),
                 nvidia=device(True,codec=rng.choice(["task","avc","hevc","av1"]),bit_depth=rng.choice([None,8,10]),
                               rate_control=rng.choice(["auto","cqp","vbr","cbr"]),bitrate_kbps=rng.choice([None,100,120000,120001])),
                 nvidia_min_free_mib=rng.choice([1023,1024,8192,32768,32769]))
        case("generated read "+str(i),get(p,rng.randrange(-2147483648,2147483648),str(rng.randrange(-10,10))))
        case("generated overlay "+str(i),overlay(base,device(bool(i%2),quality=rng.choice([None,0,255]),preset=rng.choice([None,"", "合\0"]),
                                       rate_control=rng.choice(["auto","cqp","vbr",""]),bitrate_kbps=rng.choice([None,0,4294967295])),
                                       rng.choice(["av1","h264","hevc","合\0"])))
    # Raw duplicated object fields model stored serde Value's last-wins, not PUT/raw struct decoding.
    dup=get(policy())
    raw=json.dumps(dup,separators=(",",":")).replace('"slots":2','"slots":0,"slots":2',1)
    case("stored duplicate last",raw=raw,known=view(policy(),7))
    case("invalid JSON",raw='{"op":')
    case("fictional sequence root hold",get([]),held=True)
    case("fictional nested sequence hold",get(policy(intel=[])),held=True)
    case("out of i32 stored version hold",get(policy(),2147483648),held=True)
    case("negative zero typed version hold",raw=json.dumps(get(policy(),0)).replace('"version": 0','"version": -0'),held=True)
    case("capacity nontext hold",get(capacity=3),held=True)
    case("whole exponent hold",raw='{"op":"policy_get","row":null,"ignored":1e2}',held=True)
    case("whole depth hold",raw='{"op":"policy_get","row":null,"ignored":'+'['*128+'0'+']'*128+'}',held=True)
    case("whole node hold",{"op":"policy_get","row":None,"ignored":[0]*200001},held=True)
    case("input bytes hold",{"op":"policy_get","row":None,"ignored":"x"*(4*1024*1024)},held=True)
    with tempfile.TemporaryDirectory(prefix="vr-local-policy-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-local-policy-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-local-policy-oracle"
        passed=held=0
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"]);held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:
                found={"detail":actual["detail"]} if "detail" in actual else actual["body"]
                assert same(found,known),(label,found,known)
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic local render policy cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
