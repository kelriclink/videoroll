"""Exact original Rust numeric warnings and issue classification vs C.
Tiny offline source-function oracle, pinned serde_json/unicode-normalization.
No DB/model/network/worker or full Rust build.
"""
import json,os,pathlib,subprocess,tempfile,random
ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_quality_core_test"

def source():
    q=(ROOT/"rust/src/media/translation_quality.rs").read_text()
    c=(ROOT/"rust/src/media/translation_context.rs").read_text()
    def extract(s,a,b):
        i=s.index(a);return s[i:s.index(b,i)]
    numeric=extract(q,"fn norm(s:","pub fn validate_glossary")
    issues=extract(q,"pub fn issues(","#[cfg(test)]")
    context_norm=extract(c,"fn clean(s:","fn terminal(")+extract(c,"fn norm(s:","fn memory_id(")
    context_quality=extract(c,"pub fn quality(","#[cfg(test)]")
    return '''use serde_json::{Value,json};
use std::io::{self,Read};
pub struct SubtitleCue { pub text:String }
mod translation_quality {
    use super::SubtitleCue;
    use serde_json::{Value,json};
    use std::collections::BTreeSet;
    use unicode_normalization::UnicodeNormalization;
'''+numeric+issues+'''
}
mod translation_context {
    use super::SubtitleCue;
    use serde_json::{Value,json};
    use unicode_normalization::UnicodeNormalization;
'''+context_norm+context_quality+'''
}
fn strings(v:&Value)->Vec<String>{v.as_array().unwrap().iter().map(|s|s.as_str().unwrap().to_owned()).collect()}
fn run(c:&Value)->Value{
    use translation_quality::{missing_numbers,issues,blocking};
    match c["mode"].as_str().unwrap(){
      "numbers"=>json!({"ok":true,"value":missing_numbers(c["source"].as_str().unwrap(),c["target"].as_str().unwrap())}),
      "blocking"=>json!({"ok":true,"blocking":blocking(c["issues"].as_array().unwrap())}),
      _=>{
        let source:Vec<_>=strings(&c["source"]).into_iter().map(|text|SubtitleCue{text}).collect();
        let target=strings(&c["target"]);
        let value=issues(&source,&target,&c["constraints"]);
        json!({"ok":true,"blocking":blocking(&value),"value":value})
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
    def num(s,t):cases.append(dict(mode="numbers",source=s,target=t))
    def issue(s,t,c):cases.append(dict(mode="issues",source=s,target=t,constraints=c))
    for a,b in [
      ("200 million","2亿"),("1,200.00","１２００"),("SCP-145","异常-145"),
      ("10 10 volts","10伏"),("-0.50","-0.5"),("2 billion","20亿"),
      ("450W","4500W"),("-12","12"),("0.125","125"),
      ("1.234,50","1234.5"),("0.125万","1250"),("2 trillion","2兆"),
      ("1 million","1"),("2 thousandish","2"),("2 million_foo","2"),
      ("2 million.foo","2000000"),("2 million中文","2000000"),
      ("+1","1"),("-0","0"),("A-01","-1"),("a-0.5","-0.5"),
      ("SCP-145万","145"),("x-2","-2万"),("１２３．４","123.4"),
      ("①②③","123"),("²³ ¼","23"),("١٢٣","123"),("1\u0085million","1000000"),
      ("１，２３４","1234"),("1.234.567","1234567"),("1,2,3","123"),
      ("1,000,00","100000"),("000.100","100"),("000.100","0.1"),
      ("9"*97,"0"),("9"*96+"兆","0"),("1 11 2 22 3 33 4 44 5 55 6 66 7 77",""),
      ("\0-1","\0-1"),("",""),("1E3","1000"),("Ω-1","1"),("İ-1","1"),
    ]:num(a,b)
    rng=random.Random(1701)
    values=["0","01","123","0.125","1.200","1,234.50","1.234,50","1,2,3","-1","+2","Ａ-145","９９","①","\0","١٢٣","2.50"]
    suffixes=[""," million"," billion"," thousand"," trillion","万","億","兆"," millionx","_","\u3000W"]
    for _ in range(150):
        left=" ".join(rng.choice(values)+rng.choice(suffixes) for _ in range(rng.randrange(0,9)))
        right=" ".join(rng.choice(values)+rng.choice(suffixes) for _ in range(rng.randrange(0,9)))
        num(left,right)
    hard={"source":"resistor","target":"电阻","mode":"hard","applies_to_blocks":[1]}
    pref={"source":"resistor","target":"电阻","mode":"preferred","applies_to_blocks":[1]}
    issue(["a resistor"],["元件"],[hard]);issue(["a resistor"],["电阻"],[hard]);issue(["a resistor"],["元件"],[pref])
    issue(["450W","different 10","third"],["4500W","重复","重复"],[])
    issue(["ABC","DEF"],["straße","STRASSE"],[])
    issue(["ABC","DEF"],["ΟΣ","ος"],[])
    issue(["ABC","DEF"],["İ","i\u0307"],[])
    issue(["ABC","DEF"],["①②","12"],[])
    issue(["ABC","ABC"],["相同","相同"],[])
    issue(["ABC","DEF"],["",""],[])
    issue(["ABC","DEF","GHI"],["\u3000\u0085","x"],[])
    issue(["ABC"],["\0"],[dict(hard,target="\0")])
    issue(["ABC"],["ＦＯＯ\u3000ＢＡＲ"],[dict(hard,target="foo bar")])
    issue(["ABC"],["ß"],[dict(hard,target="ss")])
    issue(["ABC"],["ς"],[dict(hard,target="σ")])
    issue(["ABC"],["A"],[dict(hard,target="",applies_to_blocks=[0,1,2,1,"1",-1])])
    issue(["ABC"],[],[{"applies_to_blocks":[1],"mode":"hard"}])
    issue([],["extra"],[hard])
    issue(["ABC"],["test"],None)
    issue(["abc"],["zero"],[dict(hard,source={"a":1},applies_to_blocks=[2])])
    issue(["abc"],["none"],[dict(hard,source={"a":[{"nested":"small"}]},applies_to_blocks=[1]*64)])
    issue(["abc"],["abababababac"],[dict(hard,target="abababac",applies_to_blocks=[1,1,1])])
    issue(["abc"],["a"*600+"b"],[dict(hard,target="a"*239+"b",applies_to_blocks=[1,1,1])])
    issue(["abc"],["a"*600+"b"],[dict(hard,target="a"*239+"z",applies_to_blocks=[1,1,1])])

    issue(["A"*4000+"B","A"*4000+"C"],["重复","重复"],[])
    issue(["ABCD","EFGH"],["a"*4000+"X","a"*4000+"Y"],[])
    for _ in range(100):
        src=[rng.choice(["ABC","DEF","abc","450W","10 million","测试","İ","A\0B"]) for _ in range(rng.randrange(0,6))]
        tgt=[rng.choice(["重复","重复","重复","電阻","电阻","10","  ","","\0","ＡＢＣ"]) for _ in range(rng.randrange(0,6))]
        cons=[dict(source="fixture",target=rng.choice(["重复","电阻","abc",""]),mode=rng.choice(["hard","preferred",None]),applies_to_blocks=[rng.randrange(0,8),1,"2",None]) for _ in range(rng.randrange(0,4))]
        issue(src,tgt,cons)
    for arr in [[],[{"severity":"error","type":"number_mismatch"}],[{"severity":"error","type":"hard_term_missing"}],[{"severity":"warning","type":"hard_term_missing"}],[{"severity":"error"}],[None], [{"severity":"error","type":"number_mismatch"},{"severity":"error","type":"empty_translation"}]]:
        cases.append(dict(mode="blocking",issues=arr))
    with tempfile.TemporaryDirectory(prefix="vr-rust-quality-oracle-") as tmp:
        root=pathlib.Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="quality-source-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nunicode-normalization="=0.1.26"\n')
        (root/"src/main.rs").write_text(source())
        env=dict(os.environ,CARGO_BUILD_JOBS="1",CARGO_NET_OFFLINE="true",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=run([str(root/"target/debug/quality-source-oracle")],cases)
        c=run([str(CORE)],cases)
        assert len(rust)==len(c)==len(cases)
        for i,(a,b) in enumerate(zip(rust,c)):
            assert a==b,("source quality differential",i,cases[i],a,b)
        print(f"PASS {len(cases)} actual original Rust numeric/quality/blocking source cases vs C",flush=True)
    def guard(source,target,constraints):
        return dict(mode="issues",source=source,target=target,constraints=constraints)
    deep="x"
    for _ in range(18):deep=[deep]
    guards=[
      (dict(mode="numbers",source="x"*65537,target=""),"quality budget"),
      (guard(["a"],["b"],[hard]*161),"invalid subtitle quality rows or constraints"),
      (guard(["a"],["b"],[dict(hard,source="x"*8193)]),"source span exceeds shape or byte budget"),
      (guard(["a"],["b"],[dict(hard,source=deep)]),"source span exceeds shape or byte budget"),
      (guard(["a"],["b"],[dict(hard,source=[None]*256)]),"source span exceeds shape or byte budget"),
      (guard(["a"],["b"],[dict(hard,source="x"*5000,applies_to_blocks=[1]*1024)]),"issue output exceeds aggregate budget"),
      (guard(["a"],["b"],[dict(hard,source=[None]*200,applies_to_blocks=[1]*512)]),"issue output exceeds aggregate budget"),
      (guard(["a"],["电阻"],[dict(hard,applies_to_blocks=[1]*1024)]*9),"constraint exceeds aggregate scope budget"),
      (guard(["a"],[],[dict(hard,applies_to_blocks=[1]*1024)]*8),"issue output exceeds aggregate budget"),
      (guard(["a"],[],[dict(hard,target="\0"*960,applies_to_blocks=[1]*1024)]*3),"issue output exceeds aggregate budget"),
      (guard(["a"],["a"*65530+"b"]*64,[dict(hard,target="a"*239+"z",applies_to_blocks=list(range(1,65)))]*32),"search exceeds aggregate work budget"),
    ]
    # Run separate requests so the harness's input cap isn't a confounder.
    for item,message in guards:
        result=run([str(CORE)],[item],timeout=15)[0]
        assert not result["ok"] and "value" not in result and message in result["error"],result
    # Duplicate matching scope IDs must not rescan the same target; no output,
    # even a source span that would be oversized if emitted is never copied.
    cached=guard(["a"],["a"*65530+"b"],[dict(hard,source="x"*9000,target="a"*239+"b",applies_to_blocks=[1]*1024)]*8)
    result=run([str(CORE)],[cached],timeout=15)[0]
    assert result=={"ok":True,"blocking":False,"value":[]},result
    print("PASS aggregate issue/output/span bytes+nodes/scope/search guards, cached duplicate search, no partial output")

if __name__=="__main__":main()
