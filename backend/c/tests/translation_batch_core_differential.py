"""Offline exact Rust pure source functions vs C batch core.
Builds only a tiny temporary serde_json oracle using cached locked version;
does not compile the backend, start a worker, touch DB or call a model.
"""
import json,os,pathlib,subprocess,tempfile,random

ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_batch_core_test"

def oracle_source():
    src=(ROOT/"rust/src/media/asr.rs").read_text()
    def extract(start,end,where=0):
        a=src.index(start,where);b=src.index(end,a)
        return src[a:b]
    translation_json=extract("fn translation_json(content:","#[cfg(test)]")
    parse_value=extract("fn parse_translation_value(parsed:","#[cfg(test)]")
    missing=extract("fn missing_runs(rows:","fn sub_batch_context")
    repair_at=src.index("async fn repair_translation(")
    affected=extract("    let affected = issues","    selective_lease",repair_at)
    repair=extract("    let parsed = translation_json(content)?;","}\n\n/// Resolve",repair_at)
    # Source body slices unchanged; only async network and lease operations are
    # replaced by deterministic supplied fixture events. No backend claim.
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
#[derive(Debug)] enum AppError { Unavailable(String) }
type AppResult<T> = Result<T,AppError>;
'''+translation_json+parse_value+missing+'''
fn repair_map(content:Option<&str>,draft:&[String],issues:&[Value])->AppResult<Vec<String>> {
    let batch=vec![();draft.len()];
'''+affected+'''
    let content=content.ok_or_else(||AppError::Unavailable("translation repair content missing".into()))?;
'''+repair+'''
}
fn strings(v:&Value)->Vec<String>{v.as_array().unwrap().iter().map(|v|v.as_str().unwrap().to_owned()).collect()}
fn run(c:&Value)->AppResult<Value>{
  match c["mode"].as_str().unwrap(){
    "parse"=>{
      let parsed=translation_json(c["content"].as_str().unwrap())?;
      let rows=parse_translation_value(&parsed,c["count"].as_u64().unwrap() as usize)?;
      Ok(json!({"ok":true,"context_eligible":rows.iter().all(|text| !text.trim().is_empty()),"rows":rows,"parsed":parsed}))
    },
    "repair"=>{
      let rows=repair_map(c["content"].as_str(),&strings(&c["draft"]),c["issues"].as_array().unwrap())?;
      Ok(json!({"ok":true,"rows":rows}))
    },
    "missing"=>{
      let runs=missing_runs(&strings(&c["rows"]),c["start"].as_u64().unwrap() as usize,c["end"].as_u64().unwrap() as usize);
      Ok(json!({"ok":true,"runs":runs}))
    },
    _=>unreachable!()
  }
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
    f=chr(96)*3
    base='{"items":[{"i":0,"text":"你好"}]}'
    cases=[]
    def parse(body,count=2):cases.append({"mode":"parse","content":body,"count":count})
    for body in [
        base,f+"json\n"+base+"\n"+f,f+"JSON "+base+f,f+base+f,
        "<think>reasoning</think>\n"+f+"json\n"+base+"\n"+f,
        " \ufeff\ufeff\u3000"+base+"\u0085",
        base+base,"not JSON","[]","null","{}",f+"json"+base,"<think>"+base,
        "prefix "+base,base+" suffix",
        '{"items":[{"i":3,"text":"四"},{"i":0,"text":"一"}]}',
        '{"items":[{"i":0,"text":""},{"i":0,"text":"A"}]}',
        '{"items":[{"i":-1,"text":"A"}]}','{"items":[{"i":1.0,"text":"A"}]}',
        '{"items":[{"i":"1","text":"A"}]}','{"items":[{"i":0,"text":false}]}',
        '{"items":[null]}','{"items":[]}',
        '{"items":[{"i":0,"i":1,"text":"old","text":"new"}]}',
        '{"items":null,"items":[{"i":1,"text":"A"}]}',
        json.dumps({"items":[{"i":0,"text":"\u3000\u0085\t😀\0A\n"}],"context_update":{"x":1},"updated_summary":"synthetic"},ensure_ascii=False),
        json.dumps({"items":[{"i":0,"text":"😀"*6001+"tail"}]},ensure_ascii=False),
        '{"items":[{"i":18446744073709551616,"text":"A"}]}',
    ]:parse(body,5)
    parse('{"items":[{"i":0},{"i":1}]}',1);parse('{"items":[]}',0)
    rng=random.Random(271828)
    for _ in range(100):
        count=rng.randrange(0,12);items=[]
        for i in range(rng.randrange(0,13)):
            items.append({"i":rng.choice([rng.randrange(-2,14),None,"1",1.2]),"text":rng.choice(["",None," \u3000","中文","\0x"," 😀 ",False])})
        parse(json.dumps({"items":items},ensure_ascii=False),count)
    def repair(content,draft,issues):cases.append(dict(mode="repair",content=content,draft=draft,issues=issues))
    missing=[{"idx":2,"type":"missing_translation"},{"idx":3,"type":"missing_translation"}]
    quality=[{"idx":2,"type":"glossary_mismatch"},{"idx":3,"type":"missing_translation"}]
    draft=["A","","","D"]
    for body in ['{"items":[{"i":1,"text":"B"}]}','{"items":[{"i":2,"text":" C "},{"i":1,"text":"B"}]}',
                 '{"items":[{"i":3,"text":"bad"}]}','{"items":[{"i":1,"text":"B"},{"i":1,"text":"again"}]}',
                 '{"items":[{"i":-1,"text":"bad"}]}','{"items":[{"i":1,"text":"  "}]}',
                 '{"items":[{"i":1,"text":null}]}','{"items":[]}','{}',None]:
        repair(body,draft,missing);repair(body,draft,quality)
    repair("not JSON",draft,[{"idx":1,"type":"number_mismatch"}])
    repair("not JSON",draft,[{"idx":0,"type":"other"},{"idx":99,"type":"whatever"}])
    repair('{"items":[{"i":1,"text":"B"}]}',draft,missing+[{"idx":1,"type":"number_mismatch"}])
    for _ in range(100):
        rows=[rng.choice(["","A"," ","\0"]) for _ in range(rng.randrange(0,16))]
        start=rng.randrange(len(rows)+1);end=rng.randrange(start,len(rows)+1)
        cases.append(dict(mode="missing",rows=rows,start=start,end=end))
    with tempfile.TemporaryDirectory(prefix="vr-rust-translation-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="translation-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(oracle_source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/translation-source-oracle")],cases)
        c=run([str(CORE)],cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("source differential",i,cases[i],a,b)
        assert len(rust)==len(c)==len(cases)
        print(f"PASS {len(cases)} exact original Rust pure source function cases vs C",flush=True)
    # Original Rust adaptive worker fixture sequences and additional guards.
    plans=[
      (["","","",""],4,True,["error","fill","fill"],[[0,4],[0,2],[2,4]],["X"]*4,2,None),
      (["A","","","D"],4,True,["fill"],[[1,3]],["A","X","X","D"],4,None),
      (["","","",""],4,True,[[0,1,3],"fill"],[[0,4],[2,3]],["X"]*4,4,None),
      (["","","",""],4,True,[[],"fill","fill"],[[0,4],[0,2],[2,4]],["X"]*4,4,None),
      (["A","","","D",""],1,True,["fill","fill","fill"],[[1,2],[2,3],[4,5]],["A","X","X","D","X"],1,None),
      ([""],1,True,[[]],[[0,1]],[""],1,"single subtitle still missing after targeted repair"),
      (["","",""],3,False,[[0]],[[0,3]],["X","",""],3,"translation rows missing; automatic batch reduction disabled"),
      (["","",""],3,True,["fatal"],[[0,3]],["","",""],3,"translation batch failed without subdivision"),
      (["A","B"],2,True,[],[],["A","B"],2,None),
    ]
    inputs=[dict(mode="plan",rows=r,width=w,shrink=sh,events=ev) for r,w,sh,ev,*_ in plans]
    result=run([str(CORE)],inputs)
    for i,(case,actual) in enumerate(zip(plans,result)):
        _,_,_,_,calls,rows,width,error=case
        expected=dict(calls=calls,rows=rows,width=width,ok=error is None)
        if error:expected["error"]=error
        assert actual==expected,("plan",i,actual,expected)
    print(f"PASS {len(plans)} original adaptive fixture/guard schedules")
if __name__=="__main__":main()
