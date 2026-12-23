"""Exact original Rust glossary/mentions/constraints/protection vs C.
Tiny offline source-function oracle with locked unicode-normalization.
No DB, REST, network, or full Rust backend.
"""
import json,os,pathlib,subprocess,tempfile,random
ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_glossary_core_test"

def source():
    q=(ROOT/"rust/src/media/translation_quality.rs").read_text()
    c=(ROOT/"rust/src/media/translation_context.rs").read_text()
    k=(ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
    def extract(s,a,b):
        i=s.index(a);return s[i:s.index(b,i)]
    norm=extract(q,"fn norm(s:","// Decimal arithmetic")
    glossary=extract(q,"pub fn validate_glossary(","pub fn issues(")
    context=extract(c,"fn clean(s:","fn terminal(")+extract(c,"fn norm(s:","fn memory_id(")+extract(c,"pub fn mentions(","fn field(")
    term=extract(k,"pub(crate) fn normalize_term(","fn validate(")
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
pub struct SubtitleCue { pub text:String }
#[derive(Debug)] pub enum AppError { Invalid(String) }
pub type AppResult<T>=Result<T,AppError>;
mod subtitle_knowledge_write_v1 {
'''+term+'''
}
mod translation_context {
    use unicode_normalization::UnicodeNormalization;
'''+context+'''
}
mod translation_quality {
    use super::SubtitleCue;
    use super::translation_context::mentions;
    use serde_json::{Value,json};
    use std::collections::BTreeSet;
    use unicode_normalization::UnicodeNormalization;
'''+norm+glossary+'''
}
fn run(c:&Value)->Value{
    use translation_quality::{validate_glossary,glossary_contains,protect_glossary,constraints};
    use translation_context::mentions;
    match c["mode"].as_str().unwrap(){
      "validate"=>match validate_glossary(&c["glossary"]){Ok(())=>json!({"ok":true}),Err(AppError::Invalid(s))=>json!({"ok":false,"error":s})},
      "contains"=>json!({"ok":true,"value":glossary_contains(&c["glossary"],c["term"].as_str().unwrap())}),
      "mentions"=>json!({"ok":true,"value":mentions(c["source"].as_str().unwrap(),c["needle"].as_str().unwrap())}),
      "protect"=>{
        let mut memory:Value=serde_json::from_str(c["memory_raw"].as_str().unwrap()).unwrap();
        protect_glossary(&mut memory,&c["glossary"]);json!({"ok":true,"value":memory})
      },
      _=>{
        let batch:Vec<SubtitleCue>=c["batch"].as_array().unwrap().iter().map(|v|SubtitleCue{text:v.as_str().unwrap().to_owned()}).collect();
        json!({"ok":true,"value":constraints(&batch,&c["glossary"],&c["memory"])})
      }
    }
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
    def validate(g):cases.append(dict(mode="validate",glossary=g))
    def contains(g,t):cases.append(dict(mode="contains",glossary=g,term=t))
    def mentions(s,n):cases.append(dict(mode="mentions",source=s,needle=n))
    def constraints(batch,g,m):cases.append(dict(mode="constraints",batch=batch,glossary=g,memory=m))
    def protect(g,m):cases.append(dict(mode="protect",glossary=g,memory_raw=json.dumps(m,ensure_ascii=False)))
    glossary={"Volts":"伏特","PCB board":"电路板"}
    memory={"terminology":[{"source":"volts","target":"伏"},{"source":"resistor","target":"电阻"}],
            "characters":[{"name":"PCB","aliases":["PCB-board"],"target_name":"旧译名"}],"topic":"untouched"}
    protect(glossary,memory);validate(glossary);validate({"PCB-board":"甲","pcb board":"乙"})
    for g in [None,{},[],1,"foo",{"":"A"},{"  ":"A"},{"-__":"A"},{"x":""},{"x":"  "},{"x":None},
              {"x":False},{"x":"😀"*240},{"x":"😀"*241},{"😀"*240:"A"},{"A"*241:"B"},
              {"Ａ-Ｂ":"X","a_b":"Y"},{"Σ":"X","σ":"Y"},{"a\0b":"X"},
              {"term"+str(i):"X" for i in range(64)},{"term"+str(i):"X" for i in range(65)}]:
        validate(g)
    for t in ["volts","ＶＯＬＴＳ","PCB-board","pcb_board","PCB\u3000board","pcb","-","", "a\0b"]:
        contains(glossary,t);contains({"a\0b":"X"},t)
    for a,b in [("a resistor","resistor"),("resistors","resistor"),("xresistor","resistor"),
                ("a-resistor, resistor","resistor"),("SCP-145","SCP-145"),("abc123","123"),
                ("pcb_board","PCB"),("电路板","电路"),("straße","STRASSE"),("Σ","ς"),("İ","i\u0307"),
                ("ababa abab","aba"),("foo foo","foo"),("a\0b","\0"),("a"*4000+"TAIL","TAIL"),
                ("Foo-Bar","foo bar"),("","")]:
        mentions(a,b)
    constraints(["a resistor"],{"resistor":"电阻","capacitor":"电容"},{"terminology":[{"source":"resistor","target":"电阻器"}]})
    constraints(["Volts on PCB-board","resistor","PCB alias"],glossary,memory)
    constraints(["name alias","alias","another"],{},{"characters":[{"name":"Name","target_name":"名字","aliases":["alias","another"]}]})
    constraints(["resistor","capacitor","term"],{"resistor":" hard ","capacitor":"", "term":"术语"},{"terminology":[{"source":"CAPACITOR","target":"fallback"},{"source":"term","target":"ignored"}]})
    constraints(["b a c"],{"c":"C","b":"B","a":"A"},None)
    constraints(["- _"],{"-":"dash","_":"underscore"},None)
    constraints(["a","b"],None,{"terminology":[None,{"source":"a","target":"A"}]})
    constraints(["a","b"],[],{"characters":[{"name":"x","target_name":"X","aliases":[None,1,"a","b"]}]})
    constraints(["foo","FOO"],{},{"terminology":[{"source":"foo","target":" first "},{"source":"FOO","target":"second"}]})
    protect(glossary,{"terminology":[None,{"source":"x","aliases":["pcb board"]},{"source":"y","target":"z"}],"characters":False})
    for m in [None,[],1,{},{"terminology":[],"characters":[]}]:protect(glossary,m)
    rng=random.Random(72191)
    terms=["foo","FOO","foo-bar","foo_bar","PCB board","Volts","straße","strasse","Σ","ς","电阻","a\0b","---","İ"]
    for _ in range(100):
        g={rng.choice(terms):rng.choice(["甲","乙"," ","X",None]) for _ in range(rng.randrange(0,6))}
        batch=[" ".join(rng.choice(terms) for _ in range(rng.randrange(0,5))) for _ in range(rng.randrange(0,8))]
        m={"terminology":[{"source":rng.choice(terms),"target":rng.choice(["A","B","","😀"])} for _ in range(rng.randrange(0,8))],
           "characters":[{"name":rng.choice(terms),"target_name":rng.choice(["A","B",""]),"aliases":[rng.choice(terms) for _ in range(rng.randrange(0,3))]} for _ in range(rng.randrange(0,5))]}
        constraints(batch,g,m);protect(g,m);contains(g,rng.choice(terms));validate(g)
    # 64 output limit; Rust BTreeMap key ordering.
    constraints([" ".join("term"+str(i) for i in range(80))],{"term"+str(i):"X" for i in reversed(range(80))},{})
    with tempfile.TemporaryDirectory(prefix="vr-rust-glossary-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="glossary-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nunicode-normalization="=0.1.26"\n')
        (root/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/glossary-source-oracle")],cases)
        c=run([str(CORE)],cases)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("source glossary differential",i,cases[i],a,b)
        print(f"PASS {len(cases)} actual original Rust glossary/mention/constraint/protection source cases vs C",flush=True)
    # Generated shape guards align with quality consumer aggregate scope.
    guards=[
        (dict(mode="constraints",batch=["x"],glossary={},memory={"characters":[{"name":"x","target_name":"X","aliases":["x"]*65}]}),"aliases exceed budget"),
        (dict(mode="constraints",batch=[" ".join("t"+str(i) for i in range(64))]*1024,glossary={"t"+str(i):"X" for i in range(64)},memory={}),"aggregate scope budget"),
        (dict(mode="protect",glossary={"x":"X"},memory_raw=json.dumps({"terminology":[None]*1025})),"memory rows exceed budget"),
        (dict(mode="protect",glossary={"x":"X"},memory_raw=json.dumps({"x":"a"*(2*1024*1024)})),"memory exceeds budget"),
    ]
    for item,error in guards:
        result=run([str(CORE)],[item])[0]
        assert not result["ok"] and "value" not in result and error in result["error"],result
    print("PASS glossary alias/aggregate scope/memory shape guards, no partial output")

if __name__=="__main__":main()
