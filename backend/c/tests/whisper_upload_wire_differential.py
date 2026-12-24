#!/usr/bin/env python3
"""Original upload typed admission and wire arithmetic vs pure virtual C.
No actual multipart bytes/parser, path, model, file, extraction, network or
live receipt. Rust test injects field/chunk and virtual IO results.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_whisper_upload_wire_test"
SRC=(REPO/"rust/src/subtitle_model_upload_v1.rs").read_text()
NAMES=(REPO/"rust/src/subtitle_models_v1.rs").read_text()
NAME=NAMES[NAMES.index("pub(crate) fn name_is_valid("):NAMES.index("pub(crate) fn dir_bytes(")].replace("pub(crate) ","")
MAX=SRC[SRC.index("const MAX_ZIP:"):SRC.index("#[derive(Deserialize)]")]
ADMISSION=SRC[SRC.index("    let name = params.name.trim();"):SRC.index("    let root = subtitle_models_v1::model_dir();")]
ADMISSION=ADMISSION.replace("params.name.trim()",'v["name"].as_str().unwrap_or("").trim()').replace("subtitle_models_v1::name_is_valid","name_is_valid")
ADMISSION=ADMISSION.replace('std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")\n            .ok()\n            .as_deref()','v["gate"].as_str()').replace("    if !matches!(",'    ledger.name=name.to_owned();\n    if !matches!(').replace(".await","")
ROOT=SRC[SRC.index("    let root = subtitle_models_v1::model_dir();"):SRC.index("    let temporary = root.join(")]
ROOT=ROOT.replace('    let root = subtitle_models_v1::model_dir();\n    fs::create_dir_all(&root).await?;\n    let dest = root.join(name);\n    if fs::try_exists(&dest).await? {','    ledger.attempts|=1; io(v,"root_ok")?;\n    ledger.attempts|=2; io(v,"dest_probe_ok")?;\n    if v["dest_exists"]==json!(true) {')
LOOP=SRC[SRC.index("        let mut total = 0u64;"):SRC.index("        let data = tokio::task::spawn_blocking(")]
LOOP=LOOP.replace(".await","").replace("        drop(file);","")
ORACLE='''use serde_json::{json,Value};
use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Invalid(String),Conflict(String),TooLarge(String),Io}
#[derive(Default)] struct Ledger{name:String,completed_bytes:u64,completed_writes:usize,attempts:u32}
fn io(v:&Value,k:&str)->Result<(),AppError>{if v[k]==json!(true){Ok(())}else{Err(AppError::Io)}}
struct Multipart<'a>{v:&'a Value}
struct Field<'a>{v:&'a Value,i:usize}
struct Chunk{size:u64,write_ok:bool}
impl Chunk{fn len(&self)->u64{self.size}}
impl<'a> Multipart<'a>{fn next_field(&mut self)->Result<Option<Field<'a>>,()>{match self.v["first"].as_i64(){Some(0)=>Err(()),Some(1)=>Ok(None),Some(2)=>Ok(Some(Field{v:self.v,i:0})),_=>panic!("fixture invalid")}}}
impl<'a> Field<'a>{fn name(&self)->Option<&'a str>{self.v["field_name"].as_str()}fn file_name(&self)->Option<&'a str>{self.v["filename"].as_str()}
 fn chunk(&mut self)->Result<Option<Chunk>,()>{let a=self.v["chunks"].as_array().unwrap();if self.i>=a.len(){return Ok(None)}let c=&a[self.i];self.i+=1;
 if c["malformed"]==json!(true){Err(())}else{Ok(Some(Chunk{size:c["size"].as_u64().unwrap(),write_ok:c["write_ok"]==json!(true)}))}}}
struct VirtualFile<'a>{v:&'a Value,ledger:&'a mut Ledger}
impl VirtualFile<'_>{fn write_all(&mut self,c:&Chunk)->Result<(),AppError>{if !c.write_ok{return Err(AppError::Io)}self.ledger.completed_bytes+=c.size;self.ledger.completed_writes+=1;Ok(())}
 fn flush(&mut self)->Result<(),AppError>{self.ledger.attempts|=8;io(self.v,"flush_ok")}
 fn sync_all(&mut self)->Result<(),AppError>{self.ledger.attempts|=16;io(self.v,"sync_ok")}}
'''+NAME+MAX+'''
fn process(v:&Value,ledger:&mut Ledger)->Result<(),AppError>{let mut multipart=Multipart{v};
'''+ADMISSION+ROOT+'''
 ledger.attempts|=4;io(v,"temp_open_ok")?;let mut file=VirtualFile{v,ledger};
'''+LOOP+'''
 Ok(())}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();let mut l=Ledger::default();let r=process(&v,&mut l);
 let (ready,status,detail)=match r{Ok(())=>(true,0,"ready for extraction (fixture only)".to_owned()),
 Err(AppError::Invalid(s))=>(false,400,format!("invalid input: {s}")),Err(AppError::Conflict(s))=>(false,409,format!("conflict: {s}")),
 Err(AppError::TooLarge(s))=>(false,413,format!("payload too large: {s}")),Err(AppError::Io)=>(false,500,"internal server error".to_owned())};
 println!("{}",json!({"ready":ready,"status":status,"detail":detail,"name":l.name,"completed_bytes":l.completed_bytes,"completed_writes":l.completed_writes,"attempts":l.attempts}));}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","std::env","model_dir()","spawn_blocking","Uuid::","extract("))

MAX_ZIP=20*1024**3
U64=(1<<64)-1

def chunk(size,write_ok=True,malformed=False):return dict(size=size,write_ok=write_ok,malformed=malformed)
BASE=dict(name="model-v3",gate="true",first=2,field_name="file",filename="fixture.zip",root_ok=True,dest_probe_ok=True,dest_exists=False,temp_open_ok=True,chunks=[chunk(3),chunk(4)],flush_ok=True,sync_ok=True)

def cases():
    yield BASE
    for n in ("","\u3000","_model",".model","/model","foo/../bar","model:foo","模型","a"*64,"a"*65," A._-9\u202f","a\u0000b","a\u200b"):
        yield dict(BASE,name=n)
    for gate in (None,"","1","false","TRUE"," true","true\n"):
        yield dict(BASE,gate=gate,first=0)
    yield dict(BASE,first=0,root_ok=False)
    yield dict(BASE,first=1,filename=None)
    for field in (None,"","FILE","file\u0000","metadata"):
        yield dict(BASE,field_name=field,filename="not-zip")
    for filename in (None,"","file.ZIP",".ZiP","file.zip ","file.zip.exe","file.ziπ","synth\u0000.ZIP","目录.zip"):
        yield dict(BASE,filename=filename)
    yield dict(BASE,root_ok=False,dest_exists=True)
    yield dict(BASE,dest_probe_ok=False,dest_exists=True)
    yield dict(BASE,dest_exists=True,temp_open_ok=False)
    yield dict(BASE,temp_open_ok=False,chunks=[chunk(0,malformed=True)])
    for chunks in ([],[chunk(0)],[chunk(MAX_ZIP)], [chunk(MAX_ZIP-1),chunk(1),chunk(0)],
                   [chunk(MAX_ZIP+1,write_ok=False)],[chunk(5),chunk(U64)], [chunk(U64)],
                   [chunk(1),chunk(MAX_ZIP)], [chunk(1),chunk(2,malformed=True),chunk(5)],
                   [chunk(MAX_ZIP+1,malformed=True)], [chunk(10,write_ok=False),chunk(1)],
                   [chunk(1),chunk(2,write_ok=False),chunk(U64)], [chunk(1),chunk(0,write_ok=False)]):
        yield dict(BASE,chunks=chunks)
    yield dict(BASE,flush_ok=False,sync_ok=False)
    yield dict(BASE,sync_ok=False)
    yield dict(BASE,chunks=[chunk(MAX_ZIP)],sync_ok=False)
    yield dict(BASE,chunks=[chunk(1),chunk(2,malformed=True)],flush_ok=False)


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-whisper-wire-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
    holds=[dict(BASE,name="x"*4097),dict(BASE,gate="x"*4097),dict(BASE,field_name="x"*4097),dict(BASE,filename="x"*4097),dict(BASE,first=90),dict(BASE,chunks=[chunk(0)]*65537)]
    assert all(r["detail"]=="fixture hold" and not r["ready"] and r["status"]==0 for r in run(C,holds))
    ignored=[dict(BASE,name="",gate="x"*4097),dict(BASE,root_ok=False,chunks=[chunk(0)]*65537)]
    assert [r["status"] for r in run(C,ignored)]==[400,500]
    print(f"PASS {len(rows)} original source-derived virtual upload progressions, {len(holds)} conservative holds, {len(ignored)} unreachable specimens; no actual upload or extraction")
if __name__=="__main__":main()
