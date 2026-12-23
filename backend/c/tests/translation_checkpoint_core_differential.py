"""Actual original Rust pure sub_batch_context and serde checkpoint filters.
Compile the unchanged source fragments with cached locked serde, no full backend.
No filesystem checkpoint mutation, model call, DB or route activation.
"""
import json,os,pathlib,subprocess,tempfile,random,copy

ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_checkpoint_core_test"

def source():
    src=(ROOT/"rust/src/media/asr.rs").read_text()
    a=src.index("fn sub_batch_context(");b=src.index("#[derive(Debug, Serialize, Deserialize)]",a)
    sub=src[a:b]
    def struct(name):
        a=src.index("struct "+name+" {");a=src.rfind("#[derive",0,a);b=src.index("\n}",a)+2
        return src[a:b]
    a=src.index("if saved.revision == 2");b=src.index("\n                    {",a)
    partial_filter=src[a+3:b].strip()
    a=src.index(".filter(|row| {",src.index("let saved = fs::read(&checkpoint)"));b=src.index("\n                            });",a)
    final_filter=src[a:b]+"\n                            })"
    return '''use serde::{Serialize,Deserialize};
use serde_json::{Value,json};
use std::io::{self,Read};
'''+sub+"\n"+struct("PartialTranslation")+"\n"+struct("TranslationCheckpoint")+'''
fn run(c:&Value)->Value{
  let mode=c["mode"].as_str().unwrap();
  if mode=="context"{
      let parent:Value=serde_json::from_str(c["raw"].as_str().unwrap()).unwrap();
      let value=sub_batch_context(&parent,c["start"].as_u64().unwrap() as usize,c["end"].as_u64().unwrap() as usize,c["summary"].as_str().unwrap());
      return json!({"ok":true,"accepted":true,"value":value});
  }
  let batch=vec![();c["count"].as_u64().unwrap() as usize];
  let id=c["fingerprint"].as_str().unwrap();
  let identity=id.to_owned();
  let parallelism=c["parallelism"].as_u64().unwrap_or(1);
  let resume_checkpoints=c["resume"].as_bool().unwrap_or(true);
  if mode=="new"{
      let value=PartialTranslation{revision:2,fingerprint:id.to_owned(),rows:vec![String::new();batch.len()],update:Value::Null,summary:String::new()};
      return json!({"ok":true,"accepted":true,"value":value});
  }
  let raw=c["raw"].as_str().unwrap_or("");
  if mode=="partial"{
      if resume_checkpoints && raw.len()<=8*1024*1024 {
          if let Ok(saved)=serde_json::from_str::<PartialTranslation>(raw){
              if '''+partial_filter+'''{
                  return json!({"ok":true,"accepted":true,"value":saved});
              }
          }
      }
  }else{
      let saved=serde_json::from_str::<TranslationCheckpoint>(raw).ok()'''+final_filter+''';
      if let Some(value)=saved{return json!({"ok":true,"accepted":true,"value":value});}
  }
  json!({"ok":true,"accepted":false})
}
fn main(){
  let mut raw=String::new();io::stdin().read_to_string(&mut raw).unwrap();
  let input:Value=serde_json::from_str(&raw).unwrap();
  let out:Vec<Value>=input.as_array().unwrap().iter().map(run).collect();
  println!("{}",json!(out));
}
'''

def run(cmd,cases,**kwargs):
    return json.loads(subprocess.check_output(cmd,input=json.dumps(cases,ensure_ascii=False),text=True,**kwargs))

def main():
    cases=[]
    def context(parent,start=1,end=3,summary="running"):
        cases.append(dict(mode="context",raw=json.dumps(parent,ensure_ascii=False),start=start,end=end,summary=summary))
    parent={"context":{"batch":{"segment_start":10,"segment_end":14},"scene":{"batch_offset":2,"batch_count":5}},
        "translation_constraints":[{"source":"PCB","target":"电路板","mode":"hard","applies_to_blocks":[1,3,5]}],
        "translation_examples":[{"source":"x","applies_to_blocks":[10]},{"source":"y","applies_to_blocks":[12]}]}
    context(parent)
    multi=copy.deepcopy(parent)
    multi["context"]["scene_boundaries"]=[
        {"scene_id":1,"segment_start":8,"segment_end":11,"batch_start":10,"batch_end":11,"extra":"keep"},
        {"scene_id":2,"segment_start":12,"segment_end":14,"batch_start":12,"batch_end":14},
        {"scene_id":3,"segment_start":15,"segment_end":20},
    ]
    for start,end in [(0,1),(0,2),(1,3),(2,5),(3,4),(4,5)]:context(multi,start,end)
    context({"context":{"scene":None,"running_summary":"old"},"translation_examples":[]},0,1,"")
    context({"context":{"batch":None,"scene":{"batch_offset":"bad"}},"translation_constraints":"bad"},0,2,"😀\u0000")
    context({"context":{"batch":{"segment_start":0},"scene_boundaries":[{"segment_start":1,"segment_end":2}]}},0,2)
    context({"context":{"batch":{"segment_start":20},"scene_boundaries":[{"segment_start":1,"segment_end":2}],"scene":{"batch_offset":3}}},0,2)
    context({"context":{"batch":{"segment_start":20},"scene_boundaries":[None,{"segment_start":"x","segment_end":3}]}},0,1)
    for parent_value in [None,[],[1],3,"not object",{},{"context":[]},{"context":None,"preserve":True}]:context(parent_value,0,2)
    rng=random.Random(721)
    for _ in range(80):
        global_id=rng.randrange(1,50);start=rng.randrange(0,10);end=rng.randrange(start+1,12)
        parent_value={"context":{"batch":{"segment_start":global_id,"segment_end":global_id+12},"scene":{"scene_id":1,"batch_offset":rng.randrange(0,5)},
                       "scene_boundaries":[{"scene_id":j,"segment_start":global_id+j*3-1,"segment_end":global_id+j*3+1} for j in range(1,5)]},
            "translation_constraints":[{"id":j,"applies_to_blocks":[rng.randrange(0,14),None,"1",rng.randrange(0,14)]} for j in range(5)],
            "translation_examples":[{"id":j,"applies_to_blocks":[global_id+rng.randrange(0,14)]} for j in range(5)],
            "untouched":{"value":"测试"}}
        context(parent_value,start,end,rng.choice(["","摘要","😀"]))
    def restore(raw,mode="partial",fingerprint="fixture-v1",count=4,resume=True,parallelism=1):
        cases.append(dict(mode=mode,raw=raw if isinstance(raw,str) else json.dumps(raw,ensure_ascii=False),
            fingerprint=fingerprint,count=count,resume=resume,parallelism=parallelism))
    partial={"revision":2,"fingerprint":"fixture-v1","rows":["译文:alpha","","","译文:delta"],"update":None,"summary":""}
    final={"revision":8,"fingerprint":"fixture-v1","translated":["A","B","C","D"],"memory":{"topic":"seed"},"summary":"running"}
    restore(partial);restore(partial,resume=False);restore(partial,fingerprint="changed");restore(partial,count=3)
    for key in partial:
        value=dict(partial);del value[key];restore(value)
    for value in [None,[],{},True,{"nested":[1,2]},5,"x"]:
        restore(dict(partial,update=value))
    for revision in [0,1,3,8,9,2.0,"2",2**32]:restore(dict(partial,revision=revision))
    restore(dict(partial,rows=["😀"*6000,"","\u0000"," \u3000"]))
    restore(dict(partial,rows=["😀"*6001,"","","D"]))
    restore(dict(partial,rows=["A",None,"","D"]))
    restore(dict(partial,rows=["A",3,"","D"]))
    restore(dict(partial,rows="A"))
    restore(dict(partial,summary=None));restore(dict(partial,summary=1))
    restore(dict(partial,fingerprint="a\0b"),fingerprint="a\0b")
    restore(dict(partial,unknown={"x":[1,2]}))
    restore('{"revision":2,"revision":2,"fingerprint":"fixture-v1","rows":["A","","","D"],"update":null,"summary":""}')
    restore('{"revision":2,"fingerprint":"fixture-v1","rows":["A","","","D"],"update":{"x":1,"x":2},"summary":"","other":1,"other":2}')
    restore('{"revision":2,"fingerprint":"fixture-v1","rows":["A","","","D"],"update":null,"summary":"","summary":""}')
    restore("not JSON");restore("null")
    restore([2,"fixture-v1",["A","","","D"],None,""])
    restore([2,"fixture-v1",["A","","","D"],None])
    restore([2,"fixture-v1",["A","","","D"],None,"",123])
    restore([8,"fixture-v1",["A","B","C","D"]],mode="final")
    restore([8,"fixture-v1",["A","B","C","D"],None,""],mode="final")
    restore([8,"fixture-v1",["A","B","C","D"],None,"",123],mode="final")

    for parallelism in [1,2,5]:
        for revision in [2,8,9]:
            restore(dict(final,revision=revision),mode="final",parallelism=parallelism)
    for key in final:
        value=dict(final);del value[key];restore(value,mode="final")
    for row in [""," \u3000\u0085","\0","😀"*6001,None,False]:
        restore(dict(final,translated=["A","B",row,"D"]),mode="final")
    restore(dict(final,memory=None),mode="final")
    restore(dict(final,summary=None),mode="final")
    restore(dict(final,memory=["x"],summary="new",unknown=42),mode="final")
    restore(final,mode="final",resume=False)
    restore(final,mode="final",fingerprint="other")
    restore('{"revision":8,"fingerprint":"fixture-v1","translated":["A","B","C","D"],"memory":{},"memory":null}',mode="final")
    restore('{"revision":8,"fingerprint":"fixture-v1","translated":["A","B","C","D"],"summary":""}',mode="final")
    for count in [0,1,5,500]:
        cases.append(dict(mode="new",fingerprint="新\u0000fingerprint",count=count))
    with tempfile.TemporaryDirectory(prefix="vr-rust-checkpoint-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="checkpoint-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\n')
        (root/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/checkpoint-source-oracle")],cases)
        c=run([str(CORE)],cases)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("checkpoint source differential",i,cases[i],a,b)
        print(f"PASS {len(cases)} original Rust context/checkpoint source cases vs C",flush=True)
    # Additional C-only defensive guards; these corrupt contexts can panic or
    # exceed the original Rust input assumptions, never use them as worker input.
    unsafe=[
        dict(mode="context",raw='{"context":{"batch":1}}',start=0,end=2,summary=""),
        dict(mode="context",raw='{"context":{"batch":{"segment_start":18446744073709551615}}}',start=0,end=2,summary=""),
        dict(mode="context",raw='{"context":{"batch":{"segment_start":1},"scene_boundaries":[{"segment_start":2,"segment_end":1}]}}',start=0,end=3,summary=""),
        dict(mode="context",raw="{}",start=2,end=2,summary=""),
    ]
    a=run([str(CORE)],unsafe)
    assert all(not v["ok"] and not v["accepted"] for v in a),a
    print("PASS malformed coordinates and overflow fail closed")

if __name__=="__main__":main()
