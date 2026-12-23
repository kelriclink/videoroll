#!/usr/bin/env python3
"""Exact Rust dictionary parser source oracle; no archive or DB route."""
import json
import os
import pathlib
import random
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_DICTIONARY_CORE_TEST",
                             ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_import_core_test"))
def source():
    t=(ROOT/"rust/src/subtitle_dictionary_parse_v1.rs").read_text()
    draft=t[t.index("#[derive(Debug, Clone, Default)]"):t.index("pub fn normalize")]
    draft=draft.replace("Debug, Clone, Default","Debug, Clone, Default, serde::Serialize",1)
    compact=t[t.index("pub fn compact"):t.index("fn parse_cedict")]
    base=""
    nonempty=""
    parsers=t[t.index("fn parse_cedict"):t.index("fn xml_lang")]
    return """
use serde_json::{Value,json};
use std::{collections::HashMap,fs::File,io::{BufRead,BufReader},path::Path,sync::Mutex};
// Test-only collector for the exact source send(blocking_send) call; no
// async runtime or backend worker. Source parser bodies are unchanged.
struct Sender<T>(Mutex<Vec<T>>);
impl<T> Sender<T>{
    fn blocking_send(&self,value:T)->Result<(),()> {self.0.lock().unwrap().push(value);Ok(())}
}
""" + draft + compact + base + nonempty + parsers + """
fn main(){
    let args:Vec<String>=std::env::args().collect();
    let defaults=Defaults{source_lang:args[2].clone(),target_lang:args[3].clone(),domain:args[4].clone()};
    let path=Path::new(&args[5]);
    let tx=Sender(Mutex::new(Vec::new()));
    let r=if args[1]=="cedict"||args[1]=="cc-cedict"{parse_cedict(path,&defaults,&tx)}
          else if args[1]=="csv"||args[1]=="ecdict"{parse_delimited(path,b',',&defaults,&tx)}
          else if args[1]=="tsv"||args[1]=="tab"{parse_delimited(path,b'\\t',&defaults,&tx)}
          else{parse_jsonl(path,&defaults,&tx)};
    if let Err(err)=r{println!("ERR:{err}");return}
    let rows=tx.0.into_inner().unwrap().into_iter().map(|v|v.unwrap()).collect::<Vec<_>>();
    println!("{}",serde_json::to_string(&rows).unwrap());
}
"""
def main():
    cases=[]
    def case(mode,raw,source="en",target="zh",domain="pcb"):
        cases.append((mode,raw.encode() if isinstance(raw,str) else raw,source,target,domain))
    for mode in ("cedict","cc-cedict"):
        for defaults in [("en","zh","pcb"),("","",""),(" zh "," en ","domain"),("zh","en","")]:
            case(mode,"# comment\n電路 电路 [dian4 lu4] /circuit/electricity/\n"
                 "同 同 [ tong2 ] /A/a/B/  \r\nempty\nx y [p] //\n"
                 "傳 传 [ pinyin  ] ////One/ one /二////\n"
                 "第\u3000二 [er4] /two/\n",*defaults)
        for raw in ["","", "a a [p] /x/", "a b [p] /a/ b / A /B/\n",
                    "a b [p] /"+"🦀"*241+"/"+"🦀"*240+"X/\n",
                    "a b [p] /"+" /".join(str(i) for i in range(20))+"/",
                    "a b [p] /a\u0000b/Ａ/ A /a\u0085b/\n",
                    "\ufeff傳 传 [p] /gloss/\n","a b [wrong /x/\n",
                    "a b [p] /x/\n# comment",b"a b [p] /x/\n\xff",
                    b"# \xff\n",b"\xff a [p] /x/"]:
            case(mode,raw)
    def line(value):return json.dumps(value,ensure_ascii=False)
    for mode in ("jsonl","wiktextract"):
        basic=[
            {"word":"PCB","lang_code":"en","translations":[{"lang_code":"zh","word":"电路板"}]},
            {"word":"  trace ","source_lang":"en","translations":[{"target_lang":"zh","translation":"走线"},
                {"lang_code":"en","word":"skip"},{"lang_code":None,"target_lang":"en","word":"no-lang"}],
             "senses":[{"glosses":[5]},{"glosses":[" definition "]}],"tags":["A"," a ","A",None,4,""]},
            {"term":"alternate","translations":[{"word":None,"translation":"not-fallback"},{"translation":"yes"}]},
            {"word":"blank","translations":[{"word":""}],"senses":[{"glosses":["fallback"]}]},
            {"word":"english","lang_code":"en","senses":[{"glosses":[" gloss "]},{"glosses":["later"]}]},
            {"word":"empty gloss","senses":[{"glosses":[""]},{"glosses":["later"]}]},
            {"word":"mismatch","lang_code":"fr","translations":[{"word":"x"}]},
            {"word":"","term":" alt ","translations":[{"word":"a"},{"word":" A "},{"word":"b\u0000x"}]},
            {"word":"long","translations":[{"word":"🦀"*241},{"word":"🦀"*240+"X"}]},
            {"word":"cap","translations":[{"word":str(i)} for i in range(20)]},
            {"word":"nested","translations":[1,None,{"translation":"x"}],"senses":[{"glosses":["X"]}]},
            None,[],1,{"word":"missing"}
        ]
        raw="\n".join(line(x) for x in basic)
        for defaults in [("en","zh","pcb"),("","en",""),("","",""),("en","EN","d"),(" en ","zh","d")]:
            case(mode,raw,*defaults)
        case(mode,b"\xff\n"+line(basic[0]).encode()+b"\n{broken\n[]\n")
        case(mode,"\ufeff"+line(basic[0])+"\n"+line(basic[0]))
        case(mode,'{"word":"old","word":"new","translations":[{"word":"x","word":"y"}]}')
        case(mode,'{"word":"x","translations":[{"word":"a"}],"ignored":'+"["*128+"0"+"]"*128+"}")
        case(mode,'{"word":"x","translations":[{"word":"a"}],"ignored":'+"["*126+"0"+"]"*126+"}")
        rng=random.Random(9021)
        names=["a","A","Ａ","电路","Σ","ΟΣ","ος","İ","i\u0307","🦀","a\u0000b","x\u0085y","  "]
        for _ in range(50):
            item={"word":rng.choice(names),"lang_code":rng.choice(["en","zh","",None]),
                  "translations":[rng.choice([None,{"word":rng.choice(names),"lang_code":rng.choice(["en","zh",None,""])},
                    {"translation":rng.choice(names)}]) for _ in range(rng.randrange(0,30))],
                  "senses":[{"glosses":[rng.choice(names)]}],"tags":rng.choices(names,k=rng.randrange(0,8))}
            case(mode,line(item),rng.choice(["","en"]),rng.choice(["","zh","en"]),"")
    for mode in ("csv","ecdict","tsv","tab"):
        delim="," if mode in ("csv","ecdict") else "\t"
        def record(*items):
            return delim.join('"'+str(v).replace('"','""')+'"' for v in items)
        fields=["word","term","translation","definition","collins","oxford","frq","aliases","tags","pos","source_lang","target_lang","domain","word","", "metadata"]
        values=["old","  term  ",'["A"," a ","B",null,2,"C"]',"def","1"," 1 "," +2 ","str|STR；a\\n b","x;y","noun"," en "," zh "," PCB ","last","blank","NUL\0tail"]
        case(mode,record(*fields)+"\r\n"+record(*values)+"\r\n"+record(*values[:5]))
        for defaults in [(" en "," EN-us "," domain "),("","",""),("en","en","x"),("en","zh","")]:
            case(mode,record("source","definition","aliases","target_lang","oxford")+"\n"+record("one","a; b","a\\r\\nb"," zh ","inf"),*defaults)
            case(mode,record("a","b")+" \r"+record("b","[\"a\",\"b\"]"),*defaults)
        case(mode,"\ufeff"+record("\ufeffword","translation")+"\n"+record("\ufeffxyz"," \ufeffabc"))
        case(mode,record("word","translation","word")+"\n"+record("a","x")+"\n"+record("a","x","b"))
        case(mode,record("term","translation")+"\n"+record("a",";".join(map(str,range(30)))))
        case(mode,record("a","[1,{\"a\":2},[\"b\"],\"c\"]"))
        for raw in [b"",b"\r\n\n",b"\xef\xbb\xbf", b"\xff"+delim.encode()+b"\xe1\x80Q",
                    b"\xed\xa0\x80"+delim.encode()+b"\xf0\x80\x80\x80",
                    b"a"+delim.encode()+b"\xe2\x82",
                    b"\x00"+delim.encode()+b"\x00", b'""'+delim.encode()+b'x',
                    b'"a"tail'+delim.encode()+b'x', b'"a""b"'+delim.encode()+b'x',
                    b'"a'+delim.encode()+b'b\nc', b'a"b'+delim.encode()+b'x',
                    b'"a\nb"'+delim.encode()+b'"x\r\ny"', b'a'+delim.encode()+b'"x"tail"end',
                    b'"a"\r'+b'b'+delim.encode()+b'y']:
            case(mode,raw)
        nums=["1","-1","+1","01","0",".1","1.","1e-9999","5e-324","2e-324","1e9999",
              "NaN","inf","infinity","+INF","-INF","0x1p4","1e"," 1 ","1\0", "1_0", "\u00851\u0085"]
        case(mode,record("term","translation","collins","oxford","frequency")+"\n"+
             "\n".join(record("x","y",n,n,n) for n in nums))
        # Duplicate normalized headers, ragged records and retained arbitrary metadata.
        rng=random.Random(431)
        keys=["word","term","translation","definition","frq","frequency","aliases","tags","A"," a ","\0","ΟΣ",""]
        for _ in range(20):
            headers=["word","translation"]+rng.choices(keys,k=rng.randrange(1,30))
            vals=rng.choices(["a","b","x;y","0","1"," ","[\"x\",\"y\"]","a\0b"],k=rng.randrange(1,len(headers)+4))
            case(mode,record(*headers)+"\n"+record(*vals))
        rng=random.Random(333)
        for _ in range(120):
            symbols=[b"a",b"b",b" ",b'"',delim.encode(),b"\n",b"\r",b"\xff",b"\x00",b"\xef\xbb\xbf"]
            raw=b"".join(rng.choice(symbols) for _ in range(rng.randrange(1,100)))
            case(mode,raw)
    with tempfile.TemporaryDirectory(prefix="vr-dict-parse-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="dictionary-parse-source-oracle"\nversion="0.0.0"\n'
                                    'edition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\n'
                                    'serde_json="=1.0.154"\ncsv="=1.4.0"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        oracle=p/"target/debug/dictionary-parse-source-oracle";fixture=p/"fixture.dat"
        for i,(mode,raw,source_lang,target_lang,domain) in enumerate(cases):
            fixture.write_bytes(raw)
            args=[mode,source_lang,target_lang,domain]
            expected=subprocess.check_output([str(oracle),*args,str(fixture)],text=True,timeout=5)
            actual=subprocess.check_output([str(C),*args],input=raw,timeout=5).decode()
            if expected.startswith("ERR:"):assert actual==expected,(i,args,raw[:100],expected,actual)
            else:assert json.loads(actual)==json.loads(expected),(i,args,raw[:100],expected[:400],actual[:400])
        for mode in ("tmx","tbx","unknown"):
            result=subprocess.check_output([str(C),mode,"en","zh",""],input=b"term,translation\nx,y\n").decode()
            assert result=="ERR:unsupported bounded dictionary parser format\n",result
        result=subprocess.check_output([str(C),"jsonl","en","zh",""],input=b" "* (2*1024*1024+1)).decode()
        assert result=="ERR:dictionary parser exceeds input budget or invalid defaults\n"
        result=subprocess.check_output([str(C),"csv","en","zh",""],input=b"x,"*4096+b"x").decode()
        assert result=="ERR:dictionary parser exceeds column budget\n",result
        # Bounded builder rejects rather than silently truncating accepted rows.
        result=subprocess.check_output([str(C),"cedict","en","zh",""],input=b"a b [p] /x/\n"*20000).decode()
        assert result.startswith("ERR:dictionary parser "),result[:100]
    print(f"PASS {len(cases)} actual extracted Rust/C CEDICT/JSONL/CSV/TSV draft cases; unsupported format and resource guards")
if __name__=="__main__":main()
