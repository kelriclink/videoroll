#!/usr/bin/env python3
"""Original knowledge rebuild loop vs synthetic virtual transaction events.
No SQL, DB/config/model/provider/credentials/host/files/network/live route.
Actual Rust source loop, text/hash/literal and summary; external events inert.
"""
import itertools
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_rebuild_virtual_batch_test"
SRC=(REPO/"rust/src/subtitle_knowledge_rebuild_v1.rs").read_text()
INFER=(REPO/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
HELPERS=INFER[INFER.index("pub fn embed_text("):INFER.index("pub async fn embed(")]+INFER[INFER.index("fn vector_component("):INFER.index("#[cfg(test)]",INFER.index("fn vector_component("))]
a=SRC.index("    let mut updated = 0usize;");b=SRC.index("#[cfg(test)]",a)
LOOP=SRC[a:b]
LOOP=LOOP.replace("let mut tx = state.db.pool.begin().await?;","state.begin(v)?;")
LOOP=LOOP.replace("for row in rows {","for row in rows {\n        state.start(&row);")
LOOP=LOOP.replace("embedding::embed(&config, &text).await","state.embed(&row)")
LOOP=re.sub(r'sqlx::query\("SAVEPOINT rebuild_embedding_row"\)\s*\.execute\(&mut \*tx\)\s*\.await\?;',r'state.savepoint(&row)?;',LOOP)
a=LOOP.index("                let result = sqlx::query(");b=LOOP.index("                match result {",a)
LOOP=LOOP[:a]+"                let result = state.update(&row,&literal,&model,&hash);\n"+LOOP[b:]
LOOP=re.sub(r'sqlx::query\("RELEASE SAVEPOINT rebuild_embedding_row"\)\s*\.execute\(&mut \*tx\)\s*\.await\?;',r'state.release(&row)?;',LOOP)
LOOP=re.sub(r'sqlx::query\("ROLLBACK TO SAVEPOINT rebuild_embedding_row"\)\s*\.execute\(&mut \*tx\)\s*\.await\?;',r'state.rollback(&row)?;',LOOP)
LOOP=LOOP.replace("tx.commit().await?;","state.commit(v)?;").replace("embedding::","").replace("Ok(Json(","Ok(").replace("    ))\n}","    )\n}")
ORACLE='''use serde_json::{json,Value};use sha2::{Digest,Sha256};use std::io::{self,BufRead};use std::fmt;
#[derive(Debug)] enum AppError{Fatal,Unavailable}
impl fmt::Display for AppError{fn fmt(&self,f:&mut fmt::Formatter)->fmt::Result{write!(f,"{}",match self{Self::Fatal=>"internal server error",Self::Unavailable=>"stage is not available: synthetic embedding unavailable"})}}
#[derive(Debug)] struct UpdateErr;
impl fmt::Display for UpdateErr{fn fmt(&self,f:&mut fmt::Formatter)->fmt::Result{write!(f,"synthetic row update failure")}}
struct VirtualResult(u64);impl VirtualResult{fn rows_affected(&self)->u64{self.0}}
pub struct Settings{provider:String,model:String,dimensions:usize}
struct Row{id:String,item_type:String,term:String,translation:String,domain:String,aliases:Value,title:String,content:String,description:String,spec:Value}
fn yes(v:&Value,k:&str)->bool{v[k]==json!(true)}
fn s(v:&Value,k:&str)->String{v[k].as_str().unwrap().to_owned()}
fn row(v:&Value)->Row{Row{id:s(v,"id"),item_type:s(v,"kind"),term:s(v,"term"),translation:s(v,"translation"),domain:s(v,"domain"),aliases:v["aliases"].clone(),title:s(v,"title"),content:s(v,"content"),description:s(v,"description"),spec:v.clone()}}
#[derive(Default)] struct State{begin_attempted:bool,commit_attempted:bool,trace:Vec<(String,u32)>,tuples:Vec<Value>}
impl State{
 fn begin(&mut self,v:&Value)->Result<(),AppError>{self.begin_attempted=true;if yes(v,"begin_ok"){Ok(())}else{Err(AppError::Fatal)}}
 fn start(&mut self,r:&Row){self.trace.push((r.id.clone(),0));}
 fn attempt(&mut self,bit:u32){self.trace.last_mut().unwrap().1|=bit;}
 fn embed(&mut self,r:&Row)->Result<Vec<f32>,AppError>{self.attempt(1);if r.spec["outcome"]==json!(0){Ok(r.spec["vector_bits"].as_array().unwrap().iter().map(|x|f32::from_bits(x.as_u64().unwrap() as u32)).collect())}else{Err(AppError::Unavailable)}}
 fn savepoint(&mut self,r:&Row)->Result<(),AppError>{self.attempt(2);if yes(&r.spec,"savepoint_ok"){Ok(())}else{Err(AppError::Fatal)}}
 fn update(&mut self,r:&Row,literal:&str,model:&str,hash:&str)->Result<VirtualResult,UpdateErr>{self.attempt(4);if yes(&r.spec,"update_error"){Err(UpdateErr)}else{let n=r.spec["affected"].as_u64().unwrap();if n>0{self.tuples.push(json!({"id":r.id,"literal":literal,"model":model,"hash":hash}));}Ok(VirtualResult(n))}}
 fn rollback(&mut self,r:&Row)->Result<(),AppError>{self.attempt(8);if yes(&r.spec,"rollback_ok"){Ok(())}else{Err(AppError::Fatal)}}
 fn release(&mut self,r:&Row)->Result<(),AppError>{self.attempt(16);if yes(&r.spec,"release_ok"){Ok(())}else{Err(AppError::Fatal)}}
 fn commit(&mut self,v:&Value)->Result<(),AppError>{self.commit_attempted=true;if yes(v,"commit_ok"){Ok(())}else{Err(AppError::Fatal)}}
}
'''+HELPERS+'''
fn original(v:&Value,state:&mut State)->Result<Value,AppError>{
 let config=Settings{provider:s(v,"provider"),model:s(v,"model"),dimensions:v["dims"].as_u64().unwrap() as usize};let model=model_key(&config);
 let rows=v["rows"].as_array().unwrap().iter().map(row).collect::<Vec<_>>();
'''+LOOP+'''
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();let mut state=State::default();let res=original(&v,&mut state);
 let trace=json!({"begin_attempted":state.begin_attempted,"commit_attempted":state.commit_attempted,"rows":state.trace.iter().map(|(id,attempts)|json!({"id":id,"attempts":attempts})).collect::<Vec<_>>()});
 println!("{}",match res{Ok(summary)=>json!({"ready":true,"status":0,"trace":trace,"summary":summary,"virtual_committed":state.tuples}),Err(_)=>json!({"ready":false,"status":500,"trace":trace,"detail":"internal server error"})});}}
'''
assert all(x not in ORACLE for x in ("sqlx","fs::",".await","state.db","tx.commit","providers::","local_inference::","endpoint(","std::env"))
def bits(f):return struct.unpack("<I",struct.pack("<f",f))[0]
def row(n,**kw):
    r=dict(id=f"00000000-0000-4000-8000-{n:012x}",kind="term",term=" PCB ",translation="走线",domain="electronics",aliases=[None,"  alias "," \u3000","x"],title="",content="",description="",outcome=0,vector_bits=[bits(1),bits(-0.5)],savepoint_ok=True,update_error=False,rollback_ok=True,release_ok=True,affected=1);r.update(kw);return r
BASE=dict(selected_qualified=True,load_qualified=True,begin_ok=True,commit_ok=True,provider="local",model="synthetic-model",dims=2,rows=[])
def batch(*r,**kw):return dict(BASE,rows=list(r),**kw)
def empty(n,**kw):return row(n,kind="",term="",translation="",domain="",aliases=[],title="",content="",description="",**kw)

def cases():
    yield BASE
    yield dict(BASE,begin_ok=False)
    yield dict(BASE,commit_ok=False)
    yield batch(row(1),empty(2),row(3,outcome=1,vector_bits=None),row(4,affected=0),row(5,update_error=True),row(6))
    for flags in itertools.product((False,True),repeat=7):
        embed,save,update,rollback,release,affected,commit=flags
        yield batch(row(1,outcome=0 if embed else 1,vector_bits=[bits(1),bits(-0.5)] if embed else None,savepoint_ok=save,update_error=update,rollback_ok=rollback,release_ok=release,affected=int(affected)),commit_ok=commit)
    for fail in (dict(savepoint_ok=False),dict(update_error=True,rollback_ok=False),dict(update_error=True,release_ok=False),dict(release_ok=False)):
        yield batch(row(1),row(2,**fail),row(3))
    yield batch(row(1),row(2),commit_ok=False)
    yield batch(row(1),row(2),begin_ok=False)
    yield batch(empty(1,outcome=91,vector_bits=None))
    yield batch(row(1,kind=":",term="x:",translation=" : ",domain="d:",aliases=[" ",None,"last:"],title="t:",content="c:",description="d:"))
    yield batch(row(1,kind="",term="",translation="",domain="",aliases=["  raw "," \u3000"],title="",content="",description=""))
    yield batch(row(1,aliases=[None," \u0085","  a "," last: "]),row(2,aliases=[" last: ","  a "]),row(3,aliases={"x":"y"}))
    yield batch(row(1,vector_bits=[bits(0),bits(-0.0)]),provider="openai")
    yield batch(row(1,vector_bits=[1,0x7f7fffff]),provider="local")
    yield batch(*[row(i,outcome=1,vector_bits=None) if i%3==0 else row(i,affected=0) if i%3==1 else row(i,update_error=True) for i in range(1,31)])
    yield batch(*[row(i,outcome=1,vector_bits=None) for i in range(1,22)],row(22),row(23,affected=0))


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-rebuild-virtual-batch-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={serde.parent}",*[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","SHA2","HEX")],"-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
        assert b[-2]["summary"]["failed"]==30 and len(b[-2]["summary"]["errors"])==20
        assert b[-1]["summary"]["updated"]==1 and b[-1]["summary"]["failed"]==22 and len(b[-1]["summary"]["errors"])==20
        assert all("summary" not in x and "virtual_committed" not in x for x in b if not x["ready"])
    holds=[dict(BASE,selected_qualified=False),dict(BASE,load_qualified=False),dict(BASE,provider="unknown"),dict(BASE,dims=0),batch(row(1,id="bad")),batch(row(1),row(1)),batch(row(1,outcome=91)),batch(row(1,vector_bits=None)),batch(row(1,vector_bits=[0,0])),batch(row(1,vector_bits=[0x7f800000,bits(1)])),batch(row(1,aliases=["x"]*4097)),batch(row(1,term="x"*(1024*1024+1))),batch(*[row(i) for i in range(513)]),batch(*[row(i,vector_bits=[bits(1)]*4096) for i in range(17)],dims=4096)]
    assert run(C,holds)==[dict(ready=False,status=0,detail="fixture hold")]*len(holds)
    ignored=[batch(empty(1,outcome=91,vector_bits=None)),batch(row(1,vector_bits=None),begin_ok=False),batch(row(1,outcome=1,vector_bits=None)),batch(row(1),row(2,vector_bits=None),commit_ok=False,begin_ok=False)]
    assert [x["status"] for x in run(C,ignored)]==[0,500,0,500]
    print(f"PASS {len(rows)} exact original virtual rebuild loops/summary, {len(holds)} conservative holds, {len(ignored)} ignored specimens; no model/config/SQL")
if __name__=="__main__":main()
