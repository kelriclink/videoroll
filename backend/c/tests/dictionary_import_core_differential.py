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
    parsers=t[t.index("fn parse_cedict"):t.index("pub fn parse(")]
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
          else if args[1]=="tmx"||args[1]=="tbx"{parse_xml(path,&args[1],&defaults,&tx)}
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
    for mode in ("tmx","tbx"):
        concept,group,term=("tu","tuv","seg") if mode=="tmx" else ("conceptEntry","langSet","term")
        def group_xml(lang,*texts,ns="",tag=group):
            return f'<{ns}{tag} xml:lang="{lang}">'+''.join(f'<{ns}{term}>{t}</{ns}{term}>' for t in texts)+f'</{ns}{tag}>'
        def concept_xml(*groups,ns="",tag=concept):
            return f'<{ns}{tag}>'+''.join(groups)+f'</{ns}{tag}>'
        for defaults in [("en","zh","pcb"),("","",""),(" en "," zh "," d "),("zh","en",""),("en","en","")]:
            case(mode,'<root>'+concept_xml(group_xml("en"," a  <b>word</b> here","alias"),group_xml("zh","电路","走线"),
                                          group_xml("en","A  WORD HERE","other"),group_xml("zh","第二","第二","第 三"))+'</root>',*defaults)
            case(mode,'<root>'+concept_xml(group_xml("fr","empty"),group_xml("en","a"),group_xml("zh","b"))+'</root>',*defaults)
        texts=["abc", "a&amp;b", "a<![CDATA[x]]>b", "a<!-- comment -->b",
               "a<?pi value?>b", "a<b/>b", "a<b>c</b>d", "a&#x20;b",
               "a\r\nb", "a&#13;b", " a\u3000b ", "a&amp;<![CDATA[&]]>b",
               "&#x1F980;"*241, "a&#x85;b", "a<![CDATA[]]>b"]
        for t in texts:
            case(mode,'<root>'+concept_xml(group_xml("en",t),group_xml("zh","x"))+'</root>')
        case(mode,'<root xmlns:n="urn:n" xmlns:l="urn:lang">'+
             f'<n:{concept.upper()}><n:{group.upper()} l:lang="en"><n:{term.upper()}>A</n:{term.upper()}></n:{group.upper()}>'
             f'<n:{group.upper()} xml:lang="zh"><n:{term.upper()}>B</n:{term.upper()}></n:{group.upper()}></n:{concept.upper()}></root>')
        case(mode,'<root xmlns:n="urn:n">'+
             f'<{concept}><{group} n:lang="zh" lang="en"><{term}>B</{term}></{group}>'
             f'<{group} lang="en" n:lang="zh"><{term}>A</{term}></{group}></{concept}></root>')
        case(mode,'<root>'+concept_xml(group_xml("en"," ","x","y"),group_xml("zh"," ","a","b"))+'</root>')
        case(mode,'<root>'+concept_xml(group_xml("en","x"),group_xml("zh",*map(str,range(30))))+'</root>')
        case(mode,'<root>'+concept_xml(group_xml("en",*[str(i) for i in range(30)]),group_xml("zh","x"))+'</root>')
        case(mode,'<root>'+concept_xml(group_xml("en","a"),group_xml("zh","b"),
                         concept_xml(group_xml("en","nested"),group_xml("zh","inner")))+'</root>')
        case(mode,'<root>'+concept_xml(group_xml("en",f'a<{term}>b</{term}>c'),group_xml("zh","z"))+'</root>')
        case(mode,'\ufeff<?xml version="1.0" encoding="UTF-8"?>'+concept_xml(group_xml("en","x"),group_xml("zh","y")))
        case(mode,'<?xml version="1.0" encoding="ISO-8859-1"?>'+concept_xml(group_xml("en","é"),group_xml("zh","中文")))
        case(mode,'<root><!-- <!DOCTYPE not-a-dtd> -->'+concept_xml(group_xml("en","x"),group_xml("zh","y"))+'</root>')
        if mode=="tbx":
            case(mode,'<root>'+concept_xml(group_xml("en","a"),group_xml("zh","b"),tag="termEntry")+'</root>')
        for raw in [b"",b"<root>",b"<a/><b/>",b"<a>&unknown;</a>",b"<a>&#0;</a>",
                    b'<a x="1" x="2"/>',b"<n:a/>",b"<a>\xff</a>",b"<a>\0</a>",b"<a><!--bad--x--></a>"]:
            case(mode,raw)
        rng=random.Random(123)
        for _ in range(40):
            groups=[group_xml(rng.choice(["en","zh","fr"," en ",""]),
                 *rng.choices(texts[:13],k=rng.randrange(0,5))) for _ in range(rng.randrange(0,10))]
            # Inner group descendants intentionally remain visible to outer group.
            if rng.randrange(2):
                groups.append(group_xml("en",group_xml("zh","inner")+"outer"))
            case(mode,'<root>'+concept_xml(*groups)+'</root>',rng.choice(["","en","zh"]),rng.choice(["","en","zh"]),"d")
    with tempfile.TemporaryDirectory(prefix="vr-dict-parse-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="dictionary-parse-source-oracle"\nversion="0.0.0"\n'
                                    'edition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\n'
                                    'serde_json="=1.0.154"\ncsv="=1.4.0"\nroxmltree="=0.20.0"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        oracle=p/"target/debug/dictionary-parse-source-oracle";fixture=p/"fixture.dat"
        for i,(mode,raw,source_lang,target_lang,domain) in enumerate(cases):
            fixture.write_bytes(raw)
            args=[mode,source_lang,target_lang,domain]
            expected=subprocess.check_output([str(oracle),*args,str(fixture)],text=True,timeout=5)
            actual=subprocess.check_output([str(C),*args],input=raw,timeout=5).decode()
            if expected.startswith("ERR:"):
                if mode in ("tmx","tbx"):assert actual.startswith("ERR:"),(i,args,raw[:100],expected,actual)
                else:assert actual==expected,(i,args,raw[:100],expected,actual)
            else:assert json.loads(actual)==json.loads(expected),(i,args,raw[:100],expected[:400],actual[:400])
        for mode in ("unknown",):
            result=subprocess.check_output([str(C),mode,"en","zh",""],input=b"term,translation\nx,y\n").decode()
            assert result=="ERR:unsupported bounded dictionary parser format\n",result
        result=subprocess.check_output([str(C),"jsonl","en","zh",""],input=b" "* (2*1024*1024+1)).decode()
        assert result=="ERR:dictionary parser exceeds input budget or invalid defaults\n"
        result=subprocess.check_output([str(C),"csv","en","zh",""],input=b"x,"*4096+b"x").decode()
        assert result=="ERR:dictionary parser exceeds column budget\n",result
        for mode in ("tmx","tbx"):
            for dtd in [b'<!DOCTYPE a><a/>',b'<!DOCTYPE a [<!ENTITY x "secret">]><a>&x;</a>',
                        b'<!DOCTYPE a SYSTEM "file:///nonexistent-vr-test"><a/>',
                        b'<!DOCTYPE a [<!ENTITY x SYSTEM "file:///nonexistent-vr-test">]><a>&x;</a>',
                        b'<!DOCTYPE a [<!ENTITY % p SYSTEM "file:///nonexistent-vr-test">%p;]><a/>']:
                result=subprocess.check_output([str(C),mode,"en","zh",""],input=dtd).decode()
                assert result=="ERR:dictionary XML DTD is forbidden\n",result
            result=subprocess.check_output([str(C),mode,"en","zh",""],input=b"<a>"*129+b"</a>"*129).decode()
            assert result=="ERR:dictionary XML exceeds depth or event budget\n",result
            result=subprocess.check_output([str(C),mode,"en","zh",""],input=b"<a>"+b"<b/>"*65536+b"</a>").decode()
            assert result=="ERR:dictionary XML exceeds depth or event budget\n",result
            c,g,t=(b"tu",b"tuv",b"seg") if mode=="tmx" else (b"conceptEntry",b"langSet",b"term")
            raw=b"<"+c+b">"+(b"<"+g+b' lang="en">')*100+b"<"+t+b">"+b"x"*210000+b"</"+t+b">"+(b"</"+g+b">")*100+b"</"+c+b">"
            result=subprocess.check_output([str(C),mode,"en","zh",""],input=raw,timeout=5).decode()
            assert result=="ERR:dictionary XML exceeds traversal budget\n",result
        # Bounded builder rejects rather than silently truncating accepted rows.
        result=subprocess.check_output([str(C),"cedict","en","zh",""],input=b"a b [p] /x/\n"*20000).decode()
        assert result.startswith("ERR:dictionary parser "),result[:100]
    print(f"PASS {len(cases)} actual extracted Rust/C CEDICT/JSONL/CSV/TSV/TMX/TBX draft cases; unsupported format and resource guards")
if __name__=="__main__":main()
