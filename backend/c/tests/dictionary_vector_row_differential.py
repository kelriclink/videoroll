#!/usr/bin/env python3
"""Original dictionary promotion pre-transaction row projection with injected
qualified fictional entry/settings/vector outcomes. No actual DB/SQL/model,
provider/config/credentials/files/network/route or receipt ID.
"""
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_dictionary_vector_row_test"
SRC=(REPO/"rust/src/subtitle_dictionary_v1.rs").read_text()
INFER=(REPO/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
DEFAULT=SRC[SRC.index("fn default_promote_status("):SRC.index("#[derive(Deserialize)]",SRC.index("fn default_promote_status("))]
NORMALIZE=SRC[SRC.index("fn knowledge_normalize_term("):SRC.index("async fn promote(")]
GATE=SRC[SRC.index("fn writes_enabled("):SRC.index("fn source_value(")]
GATE=GATE.replace("fn writes_enabled()","fn writes_enabled(v:&Value)").replace("fn allow_write()","fn allow_write(v:&Value)").replace("if writes_enabled()","if writes_enabled(v)").replace('std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")\n            .ok()\n            .as_deref()','v["gate"].as_str()')
a=SRC.index("    allow_write()?;",SRC.index("async fn promote("));b=SRC.index("    let row: Option<Entry>",a)
ADMIT=SRC[a:b].replace("allow_write()","allow_write(v)")
a=SRC.index("        let translations: Vec<String> = self",SRC.index("impl Entry"));b=SRC.index("        let translation = translations.first()",a)
ENTRY=SRC[a:b].replace("self\n            .translations",'item["translations"]')
a=SRC.index('    let translation = item["translations"]',SRC.index("async fn promote("));b=SRC.index("    let raw: Option<Value>",a)
TRANSLATION=SRC[a:b]
a=SRC.index('    let term = item["term"]',SRC.index("async fn promote("));b=SRC.index("    let mut tx = state.db.pool.begin()",a)
ROW=SRC[a:b].replace("crate::subtitle_embedding_infer_v1::","").replace("embed(&embedding_cfg, &embedding_text).await","outcome").replace('tracing::warn!("dictionary promotion Embedding unavailable: {err}");','let _=err;')
HELPERS=INFER[INFER.index("pub fn embed_text("):INFER.index("pub async fn embed(")]+INFER[INFER.index("fn vector_component("):INFER.index("#[cfg(test)]",INFER.index("fn vector_component("))]
ORACLE='''use serde_json::{json,Value};use sha2::{Digest,Sha256};use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Invalid(String),Conflict(String),NotFound(String),Unavailable}
type AppResult<T>=Result<T,AppError>;
pub struct Settings{provider:String,model:String}
struct Body{entry_id:String,status:String,confidence:f64}
'''+DEFAULT+NORMALIZE+GATE+HELPERS+'''
fn project(v:&Value)->AppResult<Value>{
 let f=|k:&str|v[k].as_str().map(str::to_owned);
 let body=Body{entry_id:f("entry_id").unwrap(),status:f("status").unwrap_or_else(default_promote_status),confidence:v["confidence"].as_f64().unwrap_or_else(default_promote_confidence)};
'''+ADMIT+'''
 if v["entry_found"]!=json!(true){return Err(AppError::NotFound("dictionary entry not found".into()));}
 let mut item=v["item"].clone();
'''+ENTRY+'''
 item["translations"]=json!(translations);
'''+TRANSLATION+'''
 assert!(v["load_qualified"]==json!(true));let cfg=json!({"rag_domain":v["rag_domain"]});
 let embedding_cfg=Settings{provider:f("provider").unwrap(),model:f("model").unwrap()};
 let outcome=if v["outcome"]==json!(0){Ok(v["vector_bits"].as_array().unwrap().iter().map(|x|f32::from_bits(x.as_u64().unwrap() as u32)).collect::<Vec<_>>())}else{Err(AppError::Unavailable)};
'''+ROW+'''
 Ok(json!({"item_type":"term","term":term,"normalized_term":normalized,"translation":translation,"target_lang":target_lang,"domain":domain,"aliases":aliases,"title":"","content":"","description":description,"sources":sources,"confidence":confidence,"status":status,"created_by":"dictionary_import","embedding_literal":vector,"embedding_model":embedding_model,"embedding_text_hash":embedding_hash}))
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();println!("{}",match project(&v){Ok(row)=>json!({"ready":true,"status":0,"row":row}),Err(AppError::Invalid(s))=>json!({"ready":false,"status":400,"detail":format!("invalid input: {s}")}),Err(AppError::Conflict(s))=>json!({"ready":false,"status":409,"detail":format!("conflict: {s}")}),Err(AppError::NotFound(s))=>json!({"ready":false,"status":404,"detail":format!("resource not found: {s}")}),Err(AppError::Unavailable)=>json!({"ready":false,"status":502,"detail":"upstream temporarily unavailable"})});}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","std::env","sqlx","local_inference::","providers::","endpoint("))
def bits(f):return struct.unpack("<I",struct.pack("<f",f))[0]
ITEM=dict(term="  PCB_trace-A  ",translations=[None," \u3000"," 走线 ","second"],target_lang=" zh ",domain=" electronics ",definition=" 技术定义 ",pos="n.",aliases=[None,""," alias "," x ","x"],source_name="fixture dictionary",source_slug="fixture-slug",source_url="synthetic-source",license_url="synthetic-license",license="MIT",attribution="synthetic",quality=0.75)
BASE=dict(typed=True,entry_found=True,load_qualified=True,gate="true",entry_id="00000000-0000-4000-8000-000000000001",status=None,rag_domain=" fallback ",provider="local",model="synthetic-model",confidence=None,dims=2,outcome=0,vector_bits=[bits(1),bits(-0.5)],item=ITEM)
def item(**kw):return dict(BASE,item=dict(ITEM,**kw))

def cases():
    yield BASE
    for gate in (None,"","1","false","TRUE"," true"):
        yield dict(BASE,gate=gate,entry_found=False)
    for confidence in (-1,0,0.5,1,1.1):yield dict(BASE,confidence=confidence)
    yield dict(BASE,entry_found=False)
    for translations in (None,[],{},[None,False,1," \u3000"],[" first ","second"],[" \u0085"," \u200b ","second"],[True,[],"\u3000中文\u202f"]):yield item(translations=translations)
    for target in (None,"","\u3000"," EN "," zh-CN "):yield item(target_lang=target)
    for domain in (None,"","\u3000"," selected "):yield item(domain=domain)
    yield dict(item(domain=" "),rag_domain=None)
    for defn,pos in ((None," fallback "),(""," POS "),("\u3000",None),(" first ","second"),(" "," ")):yield item(definition=defn,pos=pos)
    for aliases in (None,{},[],[1,False,{}," \u3000"," x ","x","🙂"],["x:"," y "," x:"],["a\n b","a","a"]):yield item(aliases=aliases)
    for term in ("A_B-C"," --__ ","a:b/c","ÄBC","ΣΟΣ","中 文"," \u0085A\u202fB "):
        yield item(term=term)
    for name,slug,url,license_url in (("","slug","","license"),(" ","slug"," ","license"),(None,"",None,""),(None,None,None,None),("name","slug","url","license")):
        yield item(source_name=name,source_slug=slug,source_url=url,license_url=license_url)
    yield item(license=None,attribution=None)
    for quality in (None,-0.5,0.0,0.5,1,1.5,"bad"):
        yield dict(item(quality=quality),confidence=0.5)
    for q,confidence in ((-0.0,0.0),(0.0,-0.0),(-0.0,-0.0),(0.0,0.0),(-0.5,-0.0),(None,-0.0),(-0.0,0.5)):
        yield dict(item(quality=q),confidence=confidence)
    for status in ("","\u3000"," approved ","pending","\u0085done\u202f"):yield dict(BASE,status=status)
    yield dict(BASE,provider="openai",outcome=1,vector_bits=None)
    yield dict(BASE,provider="local",outcome=1,vector_bits=None)
    yield dict(BASE,provider="openai",vector_bits=[bits(0),bits(-0.0)])
    yield dict(BASE,model="other:model",dims=1,vector_bits=[bits(0.125)])
    yield dict(item(aliases=["  raw ","", " end: "]),dims=3,vector_bits=[bits(1),1,0x7f7fffff])
    yield dict(BASE,confidence=2,entry_found=False)
    yield dict(item(translations=[]),load_qualified=False)


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-dictionary-vector-row-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={serde.parent}",*[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","SHA2","HEX")],"-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        signed_zeros=[]
        for i,(expected,actual) in enumerate(zip(a,b)):
            assert expected==actual,(i,rows[i],expected,actual)
            if expected.get("ready") and expected["row"]["confidence"]==0.0:
                want=math.copysign(1.0,expected["row"]["confidence"]); got=math.copysign(1.0,actual["row"]["confidence"])
                assert want==got,(i,rows[i],expected,actual)
                signed_zeros.append(want)
        assert -1.0 in signed_zeros and 1.0 in signed_zeros
        assert any(x.get("row",{}).get("embedding_literal") is None and x.get("ready") for x in b)
    holds=[dict(BASE,typed=False),dict(BASE,entry_id="invalid"),dict(BASE,load_qualified=False),item(term=""),item(term="a\u0000b"),item(aliases=["a\u0000b"]),item(source_name="a\u0000b"),dict(BASE,provider="unknown"),dict(BASE,dims=0),dict(BASE,vector_bits=None),dict(BASE,vector_bits=[0,0]),item(aliases=["x"]*4097),item(definition="x"*65537),item(definition="x"*(1024*1024+1))]
    assert run(C,holds)==[dict(ready=False,status=0,detail="fixture hold")]*len(holds)
    ignored=[dict(BASE,gate=None,load_qualified=False),dict(BASE,entry_found=False,load_qualified=False),dict(item(translations=[]),load_qualified=False),dict(item(source_name="a\u0000b"),outcome=1,provider="local")]
    assert [x["status"] for x in run(C,ignored)]==[409,404,400,502]
    print(f"PASS {len(rows)} exact original dictionary promotion internal row/error projections, {len(holds)} conservative holds, {len(ignored)} precedence specimens; no model/config/SQL")
if __name__=="__main__":main()
