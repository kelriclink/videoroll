"""Exact original Rust pure context merge and parallel merge source functions.
Small offline cached serde_json/unicode-normalization oracle, no worker or I/O.
"""
import json,os,pathlib,subprocess,tempfile,random,itertools
ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_memory_core_test"

def source():
    c=(ROOT/"rust/src/media/translation_context.rs").read_text()
    asr=(ROOT/"rust/src/media/asr.rs").read_text()
    def extract(s,a,b,where=0):
        i=s.index(a,where);return s[i:s.index(b,i)]
    context=extract(c,"fn clean(s:","fn terminal(")+extract(c,"fn norm(s:","fn memory_id(")+extract(c,"pub fn mentions(","pub const UNKNOWN_CONTEXT_WINDOW")
    summary=extract(asr,"let summary = if enable_summary {","return Ok((translated, update, summary));",asr.index("async fn translate_batch_once("))
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
pub struct SubtitleCue { pub text:String }
mod translation_context {
    use super::SubtitleCue;
    use serde_json::{Value,json};
    use unicode_normalization::UnicodeNormalization;
'''+context+'''
    pub const RUNNING_SUMMARY_CHARS:usize=2000;
}
mod media { pub mod translation_context { pub use crate::translation_context::RUNNING_SUMMARY_CHARS; } }
fn run(c:&Value)->Value{
    use translation_context::{merge_context,merge_parallel_context};
    if c["mode"]=="summary"{
        let parsed=&c["response"];
        let enable_summary=c["enabled"].as_bool().unwrap();
        '''+summary+'''
        let summary=if c["eligible"].as_bool().unwrap(){summary}else{String::new()};
        return json!({"ok":true,"value":summary});
    }
    let base:Value=serde_json::from_str(c["base"].as_str().unwrap()).unwrap();
    let update:Value=serde_json::from_str(c["update"].as_str().unwrap()).unwrap();
    let batch:Vec<SubtitleCue>=c["batch"].as_array().unwrap().iter().map(|v|SubtitleCue{text:v.as_str().unwrap().to_owned()}).collect();
    let scene=c["scene"].as_u64().unwrap();
    let value=if c["parallel"].as_bool().unwrap(){merge_parallel_context(&base,&update,&batch,scene)}else{merge_context(&base,&update,&batch,scene)};
    json!({"ok":true,"value":value})
}
fn main(){
    let mut raw=String::new();io::stdin().read_to_string(&mut raw).unwrap();
    let input:Value=serde_json::from_str(&raw).unwrap();
    let result:Vec<Value>=input.as_array().unwrap().iter().map(run).collect();
    println!("{}",json!(result));
}
'''

def run(cmd,cases,**kwargs):
    return json.loads(subprocess.check_output(cmd,input=json.dumps(cases,ensure_ascii=False),text=True,**kwargs))

def main():
    cases=[]
    def merge(base,update,batch,scene=1,parallel=False):
        cases.append(dict(mode="merge",base=json.dumps(base,ensure_ascii=False),update=json.dumps(update,ensure_ascii=False),batch=batch,scene=scene,parallel=parallel))
    def summary(value,enabled=True,eligible=True):cases.append(dict(mode="summary",response={"updated_summary":value},enabled=enabled,eligible=eligible))
    batch=["Alice uses a resistor."]
    update={"topic":"electronics","characters":[{"name":"Alice","target_name":"爱丽丝"},{"name":"Bob","target_name":"鲍勃"}],
            "terminology":[{"source":"resistor","target":"电阻"},{"source":"capacitor","target":"电容"}],"scene_summary":"testing"}
    merge(None,update,batch,2)
    base={"version":1,"topic":"electronics","style_notes":"style","characters":[{"name":"Alice","target_name":"爱丽丝","unknown":"retain"}],
          "terminology":[{"source":"resistor","target":"电阻"}],"ambiguities":[{"term":"Alice","resolution":"prior"}],"unknown":"keep"}
    patch={"topic":"new","style_notes":"new style","characters":[{"name":"ALICE","target_name":"艾丽斯","role":" engineer "}],
         "terminology":[{"source":"resistor","target":"电阻器"},{"source":"capacitor","target":"电容"}],
         "ambiguities":[{"term":"Alice","resolution":"new"}],"scene_summary":"next"}
    merge(base,patch,["Alice resistor capacitor"],2);merge(base,patch,["Alice resistor capacitor"],2,True)
    merge(base,{"characters":[{"name":"Alice","role":"engineer"}]},batch,2)
    for b in [None,{},[],1,"base",{"characters":None,"terminology":"bad","ambiguities":[None,1,"bad"]}]:
        for u in [None,{},[],1,"update",{"topic":"  A \u3000 B ","recent_scene":{"summary":" scene \u0085 next "}}]:
            merge(b,u,batch,0);merge(b,u,batch,0,True)
    merge({},{"characters":[{"name":"unknown","aliases":["Alice"],"target_name":"x"},{"name":"Bob","aliases":["not present"]}]},batch,1)
    merge({},{"characters":[{"name":"Bob","aliases":["  Alice  ","","\u0000","A","B","C","D","E","F","G","H"],"role":"r"}]},batch,1)
    merge({},{"characters":[{"name":"strasse","target_name":"街"}],"terminology":[{"source":"ＰＣＢ","target":"板"}]},["Straße ＰＣＢ"],1)
    merge({"characters":[{"name":"Alice","target_name":"old","aliases":["prior"]}]},{"characters":[{"name":"Alice","target_name":"","aliases":[]}]},batch,1)
    merge({"characters":[{"name":"Alice","target_name":"old"},{"name":"ＡＬＩＣＥ","target_name":"duplicate"}]},{"characters":[{"name":"alice","target_name":"new"}]},batch,1,True)
    merge({},{"scene_summary":"场"*1600},[],0)
    merge({},{"scene_summary":"  ","recent_scene":{"summary":" fallback "}},[],0)
    merge({"recent_scene":{"scene_id":1,"summary":"prior"}},{"scene_summary":" "},[],9)
    merge({},{"topic":"a"*499+"  B","style_notes":"😀"*501,"characters":[{"name":"A","notes":"😀"*501,"role":"a"*239+" B"}]},["A"],1)
    merge({},{"characters":[{"name":"a\u0000b","target_name":"x\u0000y","aliases":["a\u0000b"]}]},["a\u0000b"],1)
    for kind,key,target,limit in [("characters","name","target_name",32),("terminology","source","target",64),("ambiguities","term","resolution",32)]:
        rows=[{key:"term"+str(i),target:"old"+str(i),"keep":i} for i in range(limit+3)]
        updates=[{key:"term"+str(i),target:"new"+str(i)} for i in range(limit+5)]
        batch=[" ".join("term"+str(i) for i in range(limit+5))]
        merge({kind:rows},{kind:updates},batch,1);merge({kind:rows},{kind:updates},batch,1,True)
    rng=random.Random(20261223)
    names=["Alice","ALICE","Bob","resistor","capacitor","PCB","ＰＣＢ", "Straße","strasse","电阻","a\0b","", "  "]
    def model_row(kind):
        key,target=("name","target_name") if kind=="characters" else ("source","target") if kind=="terminology" else ("term","resolution")
        return {key:rng.choice(names),target:rng.choice(["","A"," B ","😀",None]),"meaning":"  test  ",
                "aliases":[rng.choice(names) for _ in range(rng.randrange(0,4))],"notes":rng.choice(["x","",None])}
    for _ in range(100):
        b={k:[model_row(k) for _ in range(rng.randrange(0,7))] for k in ["characters","terminology","ambiguities"]}
        u={k:[model_row(k) for _ in range(rng.randrange(0,10))] for k in ["characters","terminology","ambiguities"]}
        b["topic"]=rng.choice(["base","  ","",None]);u["topic"]=rng.choice(["new","  ","",None])
        u["scene_summary"]=rng.choice(["new"," \u3000","",None])
        batch=[" ".join(rng.choice(names) for _ in range(rng.randrange(0,5))) for _ in range(rng.randrange(0,8))]
        merge(b,u,batch,rng.randrange(0,5));merge(b,u,batch,rng.randrange(0,5),True)
    for val in [None,1,False,""," \u3000 "," summary \u0085 next ","😀"*2001,"a"*1999+" B","\u0000 x"]:
        for enabled,eligible in itertools.product([False,True],repeat=2):summary(val,enabled,eligible)
    with tempfile.TemporaryDirectory(prefix="vr-rust-memory-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="memory-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nunicode-normalization="=0.1.26"\n')
        (root/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/memory-source-oracle")],cases)
        c=run([str(CORE)],cases)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("source context merge differential",i,cases[i],a,b)
        print(f"PASS {len(cases)} actual original Rust context merge/summary source cases vs C",flush=True)
    guards=[
       (dict(mode="merge",base=json.dumps({"x":"a"*(2*1024*1024)}),update="{}",batch=[],scene=1,parallel=False),"memory exceeds budget"),
       (dict(mode="merge",base=json.dumps({"x":[None]*8193}),update="{}",batch=[],scene=1,parallel=False),"memory exceeds shape budget"),
       (dict(mode="merge",base=json.dumps({"x":"a"*(2*1024*1024-900)}),
             update=json.dumps({"characters":[{"name":"Alice","notes":"N"*500,"role":"R"*240,"target_name":"T"*120}],"scene_summary":"S"*1500}),
             batch=["Alice"],scene=1,parallel=False),"memory result exceeds aggregate shape or byte budget"),

       (dict(mode="merge",base="{}",update=json.dumps({"terminology":[{"source":"a"*155+str(i),"target":"T"} for i in range(128)]}),
             batch=["a"*4000]*1024,scene=1,parallel=False),"search exceeds aggregate budget"),
    ]
    for item,error in guards:
        result=run([str(CORE)],[item],timeout=20)[0]
        assert not result["ok"] and "value" not in result and error in result["error"],result
    print("PASS translation memory byte/shape/work guards, no partial output")
if __name__=="__main__":main()
