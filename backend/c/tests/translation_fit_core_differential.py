"""Exact original fit_batch_context and its actual ASR reference-message cost.
Offline extracted Rust, no model, DB, file checkpoint, or worker activation.
"""
import json,os,pathlib,subprocess,tempfile,random
from translation_prompt_core_differential import ROOT, CORE, run

def source():
    s=(ROOT/"rust/src/media/translation_context.rs").read_text()
    a=(ROOT/"rust/src/media/asr.rs").read_text()
    def cut(s,x,y):
        i=s.index(x);return s[i:s.index(y,i)]
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
use unicode_normalization::UnicodeNormalization;
pub struct SubtitleCue{pub text:String}
'''+cut(s,"fn clean(","fn terminal(")+cut(s,"fn norm(","fn memory_id(")+cut(s,"pub fn mentions(","fn field(")+cut(s,"pub fn prompt_tokens(","pub async fn remember(")+'''
fn run(c:&Value)->Value {
    let batch:Vec<SubtitleCue>=c["batch"].as_array().unwrap().iter().map(|v|SubtitleCue{text:v.as_str().unwrap().to_owned()}).collect();
    let base=c["base"].as_u64().unwrap();
    let budget=c["budget"].as_u64().unwrap();
'''+cut(a,"        let make_message=|ctx:&Value|{","        let base=prompt_tokens")+'''
    let selected=fit_batch_context(&c["context"],&batch,|ctx|{
        let message=make_message(ctx);
        base.saturating_add(prompt_tokens(&json!([message])))<=budget
    });
    json!({"ok":true,"value":selected})
}
fn main(){
    let mut s=String::new();io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
'''
def main():
    cases=[]
    def fit(ctx,budget,batch=None,base=0):
        cases.append(dict(mode="fit",context=ctx,batch=batch or [],base=base,budget=budget))
    def rows(k,n):
        name={"terminology":"source","characters":"name","ambiguities":"term"}[k]
        return [{name:f"{k}{i}","aliases":[f"alias {i}","Straße" if i==0 else "ς"],"opaque":"中文😀 雪 "*20} for i in range(n)]
    ctx={"context":{"memory":{"version":1,"characters":rows("characters",35),"terminology":rows("terminology",68),"ambiguities":rows("ambiguities",35),"recent_scene":{"scene_id":1,"summary":"场😀\0"*1500,"extra":"keep"},"topic":"TOPIC"*50,"style_notes":"语气😀"*30},"running_summary":"总😀\0"*500,"other":{"x":1}},"translation_constraints":[{"source":"term0","target":"固定译名","mode":"hard"}]}
    for budget in [0,80,100,120,180,250,400,700,1100,2048,3500,5000,9000,11000,18000,25000,50000,128000]:
        fit(ctx,budget,["terminology0 characters0 ambiguities0 alias 3 STRASSE σ"],base=15)
    for val in [None,False,[],{"context":False},{"context":[]},{"context":{"memory":4}},{"context":{"memory":{"recent_scene":{"summary":"abc"}}}},{"context":{"memory":{"terminology":[None,1,"x",{},{"aliases":[None,"foo"]}]}}}]:
        for b in [0,100,200,300,500,2000]:fit(val,b,["foo"])
    for b in [100,180,220,300,500,1000,3000]:
        fit({"context":{"memory":{"version":None,"recent_scene":{"scene_id":"😀","summary":"雪😀\0"*100},"topic":"a"*100,"style_notes":"β"*80},"running_summary":"中😀"*250},"translation_constraints":{"large":"x"*10000}},b)
    fit(ctx,2**64-1,[],2**64-1)
    fit(ctx,2**64-2,[],2**64-1)
    rng=random.Random(6702)
    for _ in range(80):
        x={"context":{"memory":{"version":rng.choice([1,2,None]),"topic":"话😀"*rng.randrange(1,80),"style_notes":"The \"text\" "*rng.randrange(2,30),"characters":rows("characters",rng.randrange(8)),"terminology":rows("terminology",rng.randrange(8)),"ambiguities":rows("ambiguities",rng.randrange(8))},"running_summary":"雪🎉"*rng.randrange(200)},"translation_constraints":{"term":"value"}}
        fit(x,rng.randrange(0,3000),rng.sample(["characters1","terminology0","ambiguities3","alias 4","STRASSE","text","σ","characters1x"],rng.randrange(8)),rng.randrange(200))
    with tempfile.TemporaryDirectory(prefix="vr-rust-fit-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="fit-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nunicode-normalization="=0.1.26"\n')
        (p/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=run([str(p/"target/debug/fit-source-oracle")],cases,timeout=90)
        c=run([str(CORE)],cases,timeout=90)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("fit differential",i,cases[i]["budget"],str(a)[:300],str(b)[:300])
        print(f"PASS {len(cases)} actual original Rust context fit and ASR reference-message budget vs C")
    deep="x"
    for _ in range(34):deep=[deep]
    for val in [deep,{"context":{"memory":{"topic":"x"*(2*1024*1024)}}}]:
        item=dict(mode="fit",context=val,batch=[],base=0,budget=5000)
        res=run([str(CORE)],[item],timeout=20)[0]
        assert not res["ok"] and "value" not in res,res
    # A large retained opaque context would be copied for each rejected
    # candidate. Aggregate trial accounting must stop the repeated copies.
    huge={"context":{"opaque":"x"*1100000,"memory":{"terminology":[{"source":f"t{i}","target":"x"*200} for i in range(64)],"characters":[{"name":f"c{i}","notes":"x"*200} for i in range(32)],"ambiguities":[{"term":f"a{i}","resolution":"x"*200} for i in range(32)]}}}
    result=run([str(CORE)],[dict(mode="fit",context=huge,batch=[],base=0,budget=1100300)],timeout=45)[0]
    assert not result["ok"] and "aggregate copy budget" in result["error"] and "value" not in result,result
    print("PASS depth, byte, aggregate copy guards; no partial output")
if __name__=="__main__":main()
