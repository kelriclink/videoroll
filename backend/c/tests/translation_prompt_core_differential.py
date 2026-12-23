"""Actual original Rust no-context batch and repair payload statement blocks.
Compile only extracted source style/budget/check code with tiny cached serde.
No model call, DB, full Rust backend or worker.
"""
import json,os,pathlib,subprocess,tempfile,random
ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_prompt_core_test"

def source():
    asr=(ROOT/"rust/src/media/asr.rs").read_text()
    ctx=(ROOT/"rust/src/media/translation_context.rs").read_text()
    styles=(ROOT/"rust/src/media/translation_style.rs").read_text()
    def extract(s,a,b,where=0):
        i=s.index(a,where);return s[i:s.index(b,i)]
    budget=extract(ctx,"pub fn prompt_tokens(","/// Retain all persisted records")
    check=extract(asr,"fn check_translation_prompt_budget(","async fn translation_chat")
    style=styles[:styles.index("#[cfg(test)]")]
    start=asr.index("async fn translate_batch_once(")
    base=extract(asr,"    let input = batch","    if let Some(plan)",start)
    options=extract(asr,"    if let Some(max_output) = provider.max_output_tokens","    let attempts",start)
    repair=asr.index("async fn repair_translation(")
    affected=extract(asr,"    let affected = issues","    selective_lease",repair)
    # Original early return returns unchanged draft; pure prompt oracle maps it
    # to None because no request is emitted. Other source blocks unchanged.
    affected=affected.replace("return Ok(draft.to_vec());","return Ok(None);")
    repair_body=extract(asr,"    let rows = affected","    let response = translation_chat",repair)
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
#[derive(Debug)] enum AppError { Unavailable(String) }
type AppResult<T>=Result<T,AppError>;
mod providers {
    pub struct TranslationProvider {
      pub model:String,pub api_type:String,pub temperature:f64,pub max_output_tokens:Option<u64>,
      pub context_window:Option<u64>,pub enable_thinking:bool
    }
}
mod media {
  pub mod translation_context {
    use serde_json::Value;
'''+budget+'''
  }
  pub mod translation_style {
'''+style+'''
  }
  mod asr {
    use crate::{AppResult,AppError,providers::TranslationProvider};
    use serde_json::{Value,json};
    pub struct SubtitleCue {pub text:String}
    pub struct SubtitleProfile {pub target_lang:String,pub translate_style:String}
'''+check+'''
    pub fn batch_prompt(provider:&TranslationProvider,profile:&SubtitleProfile,batch:&[SubtitleCue],research_context:&str)->AppResult<Value>{
'''+base+options+'''
        Ok(payload)
    }
    pub fn repair_prompt(provider:&TranslationProvider,profile:&SubtitleProfile,batch:&[SubtitleCue],draft:&[String],plan:&Value,issues:&[Value])->AppResult<Option<Value>>{
'''+affected+repair_body+'''
        Ok(Some(payload))
    }
  }
  pub use asr::{batch_prompt,repair_prompt,SubtitleCue,SubtitleProfile};
}
fn strings(v:&Value)->Vec<String>{v.as_array().unwrap().iter().map(|v|v.as_str().unwrap().to_owned()).collect()}
fn run(c:&Value)->AppResult<Value>{
    use media::{translation_context::{prompt_tokens,input_budget},batch_prompt,repair_prompt,SubtitleCue,SubtitleProfile};
    let mode=c["mode"].as_str().unwrap();
    if mode=="budget"{return Ok(json!({"ok":true,"value":input_budget(c["window"].as_u64().unwrap(),c["output"].as_u64())}));}
    if mode=="tokens"{return Ok(json!({"ok":true,"value":prompt_tokens(&c["messages"])}));}
    let p=&c["provider"];
    let provider=providers::TranslationProvider{model:p["model"].as_str().unwrap().to_owned(),api_type:p["api_type"].as_str().unwrap().to_owned(),
      temperature:p["temperature"].as_f64().unwrap(),max_output_tokens:p["max_output_tokens"].as_u64(),
      context_window:p["context_window"].as_u64(),enable_thinking:p["enable_thinking"].as_bool().unwrap()};
    let profile=SubtitleProfile{target_lang:c["lang"].as_str().unwrap().to_owned(),translate_style:c["style"].as_str().unwrap().to_owned()};
    let batch:Vec<_>=strings(&c["batch"]).into_iter().map(|text|SubtitleCue{text}).collect();
    if mode=="repair"{
        let draft=strings(&c["draft"]);
        return Ok(match repair_prompt(&provider,&profile,&batch,&draft,&c["plan"],c["issues"].as_array().unwrap())?{
          Some(payload)=>json!({"ok":true,"needed":true,"value":payload}),
          None=>json!({"ok":true,"needed":false})
        });
    }
    let value=batch_prompt(&provider,&profile,&batch,c["research"].as_str().unwrap())?;
    Ok(json!({"ok":true,"needed":true,"value":value}))
}
fn main(){
    let mut raw=String::new();io::stdin().read_to_string(&mut raw).unwrap();
    let input:Value=serde_json::from_str(&raw).unwrap();
    let result:Vec<Value>=input.as_array().unwrap().iter().map(|v|match run(v){
        Ok(v)=>v,Err(AppError::Unavailable(s))=>json!({"ok":false,"error":s})
    }).collect();
    println!("{}",json!(result));
}
'''
def run(cmd,cases,**kwargs):
    return json.loads(subprocess.check_output(cmd,input=json.dumps(cases,ensure_ascii=False),text=True,**kwargs))
def main():
    cases=[]
    default={"model":"fixture","api_type":"openai","temperature":0.2,"max_output_tokens":None,"context_window":None,"enable_thinking":False}
    def batch(rows,p=None,lang="zh",style="口语自然",research="reference"):
        cases.append(dict(mode="batch",batch=rows,provider=dict(default,**(p or {})),lang=lang,style=style,research=research))
    def repair(rows,draft,issues,plan,p=None,lang="zh",style="口语自然"):
        cases.append(dict(mode="repair",batch=rows,draft=draft,issues=issues,plan=plan,provider=dict(default,**(p or {})),lang=lang,style=style))
    rows=["resistor 10V","中文 😀","a\u0000b","quote\" slash/ backslash\\ \r\n\t",""]
    for st in ["口语自然","正式严谨","电商营销","高强度玩梗","custom","高强度玩梗 ","\u0000style"]:
        batch(rows,style=st)
    for api,thinking in [("openai",True),("cerebras",True),("cerebras",False),("openai",False)]:
        for max_output in [None,1,100,8192,99999]:
            batch(rows,dict(api_type=api,enable_thinking=thinking,max_output_tokens=max_output))
    batch(rows,research="😀"*8001+"tail");batch(rows,research=" a\u0000\n");batch(rows,lang="日本語")
    for window in [1,512,1024,4096,32768,128000]:
        batch(rows,dict(context_window=window,max_output_tokens=100))
        batch(rows,dict(context_window=window))
    batch([],research="")
    hard={"idx":2,"type":"hard_term_missing","severity":"error","expected":"电阻","source_span":{"key":"A","note":"😀"}}
    numeric={"idx":1,"type":"number_mismatch","severity":"warning","expected":["10"]}
    for issues in [[],[numeric],[hard],[hard,numeric],[hard,dict(hard,idx=5),dict(hard,idx=2)],
                [dict(hard,idx=0),dict(hard,idx=99),dict(hard,idx="1")],
                [dict(hard,idx=3),dict(hard,idx=1),None,dict(hard,idx=-1)],
                [{"idx":2},{"idx":1,"type":"preferred_term_missing"}]]:
        for api in ["openai","cerebras"]:
            repair(rows,["A","B","C","D",""],issues,[{"source":"抵抗","target":"电阻","mode":"hard","applies_to_blocks":[2,3]}],dict(api_type=api,max_output_tokens=100,enable_thinking=True))
    repair(rows,["A","B","C","D",""],[hard],{"arbitrary":None,"number":1.0,"literal":"\u0000"},style="高强度玩梗")
    repair(rows,["A","B","C","D",""],[hard],None,dict(context_window=512))
    repair(rows,["A","B","C","D",""],[numeric],None,dict(context_window=512))
    for window in [0,1,511,512,513,1024,4096,32768,2**64-1]:
        for output in [None,0,1,100,512,8192,100000]:cases.append(dict(mode="budget",window=window,output=output))
    for messages in [None,[],[{"content":"abc"}],[{"content":"中文😀"},{"content":"\u0000x"}],[{"content":None},{"content":1},None],{"content":"not array"}]:
        cases.append(dict(mode="tokens",messages=messages))
    rng=random.Random(7821)
    for _ in range(80):
        src=[rng.choice(rows) for _ in range(rng.randrange(0,8))]
        p={"context_window":rng.choice([None,512,2000,5000,20000]),"max_output_tokens":rng.choice([None,64,8192]),"api_type":rng.choice(["openai","cerebras"]),"enable_thinking":rng.choice([True,False])}
        if rng.choice([True,False]):batch(src,p,research=rng.choice(rows),style=rng.choice(["高强度玩梗","custom"]))
        else:
            repair(src,["draft"]*len(src),[dict(hard,idx=rng.randrange(0,9)) for _ in range(rng.randrange(0,5))],{"x":[1,2,None]},p)
    with tempfile.TemporaryDirectory(prefix="vr-rust-prompt-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="prompt-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/prompt-source-oracle")],cases)
        c=run([str(CORE)],cases)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("source prompt differential",i,cases[i],a,b)
        print(f"PASS {len(cases)} actual original Rust payload/style/budget source cases vs C",flush=True)
    # Resource guard: only selected issues/plan copied, no output on excess.
    deep="x"
    for _ in range(34):deep=[deep]
    guards=[dict(mode="repair",batch=["a"],draft=["b"],issues=[dict(hard,idx=1)],plan=deep,provider=default,lang="zh",style="custom"),
            dict(mode="repair",batch=["a"],draft=["b"],issues=[dict(hard,idx=1,source_span="x"*(2*1024*1024))],plan=None,provider=default,lang="zh",style="custom")]
    for item in guards:
        result=run([str(CORE)],[item])[0]
        assert not result["ok"] and "value" not in result and "shape budget" in result["error"],result
    # Inner row JSON escaping and second-layer prompt string escaping are
    # separately bounded before a body can be returned.
    for text,message in [("\0"*(3*1024*1024),"row data exceeds byte budget"),
                         (chr(92)*(5*1024*1024),"serialized translation prompt exceeds byte budget")]:
        item=dict(mode="batch",batch=[text],provider=default,lang="zh",style="custom",research="")
        result=run([str(CORE)],[item],timeout=20)[0]
        assert not result["ok"] and "value" not in result and message in result["error"],result
    print("PASS oversized repair plan/issue, inner/outer JSON escaping guards, no partial payload")
if __name__=="__main__":main()
