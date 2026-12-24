#!/usr/bin/env python3
"""Original typed model snapshot pre-FS materialization vs pure C tuple.
No real config/root/path resolution, filesystem, model, credentials, URL,
network or download, route or live receipt. Synthetic gate and typed wrapper.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_snapshot_request_tuple_test"
SRC=(REPO/"rust/src/subtitle_model_download_v1.rs").read_text()
EMBED=(REPO/"rust/src/subtitle_embedding_v1.rs").read_text()
MODELS=(REPO/"rust/src/subtitle_models_v1.rs").read_text()
ENGINE=SRC[SRC.index("fn def_engine("):SRC.index("#[derive(Debug, Deserialize)]")]
DEFAULT=EMBED[EMBED.index("fn default_model("):EMBED.index("#[derive(Deserialize)]",EMBED.index("fn default_model("))]
NAME=MODELS[MODELS.index("pub(crate) fn name_is_valid("):MODELS.index("pub(crate) fn dir_bytes(")].replace("pub(crate) ","")
HELPERS=SRC[SRC.index("fn model_repository("):SRC.index("fn make_url(")]+SRC[SRC.index("fn safe_embedding_name("):SRC.index("async fn snapshot_into(")]
GATE=SRC[SRC.index("fn enabled("):SRC.index("async fn snapshot(")]
GATE=GATE.replace("fn enabled()", "fn enabled(v:&Value)").replace('std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")\n            .ok()\n            .as_deref()','v["gate"].as_str()')
a=SRC.index("    if !enabled()",SRC.index("async fn snapshot_into("));b=SRC.index("    fs::create_dir_all(&root).await?;",a)
PREFIX=SRC[a:b].replace("enabled()","enabled(v)").replace("subtitle_models_v1::name_is_valid","name_is_valid")
ORACLE='''use serde_json::{json,Value};use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Invalid(String),Conflict(String)}
type AppResult<T>=Result<T,AppError>;
struct Request{engine:String,model:String,name:Option<String>,revision:Option<String>,force:bool}
'''+ENGINE+DEFAULT+NAME+HELPERS+GATE+'''
fn original(v:&Value)->AppResult<Value>{
 let op=|key:&str|v[key].as_str().map(str::to_owned);
 let wrapped=v["embedding_wrapper"]==json!(true);
 let body=Request{engine:if wrapped{"embedding".into()}else{op("engine").unwrap_or_else(def_engine)},
 model:if wrapped{op("model").unwrap_or_else(default_model)}else{op("model").unwrap()},name:op("name"),revision:op("revision"),force:v["force"]==json!(true)};
'''+PREFIX+'''
 Ok(json!({"ready":true,"status":0,"repo":repo,"name":name,"revision":revision,"force":body.force}))
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();println!("{}",match original(&v){Ok(x)=>x,Err(AppError::Invalid(s))=>json!({"ready":false,"status":400,"detail":format!("invalid input: {s}")}),Err(AppError::Conflict(s))=>json!({"ready":false,"status":409,"detail":format!("conflict: {s}")})});}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","std::env","Url","PathBuf","sqlx","local_inference"))
BASE=dict(typed=True,embedding_wrapper=False,prior_wrapper_qualified=True,gate="true",engine=None,model="large-v3",name=None,revision=None,force=False)

def cases():
    yield BASE
    for engine,model in [("openvino",m) for m in ("tiny","base","small","medium","large-v3")]+[("cuda-whisper","large-v3-turbo"),("embedding","bge-small-zh-v1.5"),("embedding","bge-m3")]:
        for forced in (False,True):yield dict(BASE,engine=engine,model=model,force=forced)
    for engine in (" OPENVINO\u202f","OpenVINO","CUDA-WHISPER","Embedding"," embedding "):
        yield dict(BASE,engine=engine,model="tiny")
    for engine in ("","bogus","BOGUS","openvino-x"):
        yield dict(BASE,engine=engine,model="")
    for gate in (None,"","false","TRUE","1"," true"):
        yield dict(BASE,gate=gate,engine="bogus")
    for model in ("","\u3000", "  large-v3\u0085", "LARGE-V3", "org/repo", "org/ repo", "org/模型", "org/repo/sub", "org//repo", "/repo", "repo/", "org/..", "org/.", "org/abc\\def", "org/a\u0085b", "org/a\u0000b"):
        yield dict(BASE,model=model,name="synthetic")
    for model in ("org/repo","org/ repo","org/模型","a"*64,"a"*65,"org/"+"x"*62):
        yield dict(BASE,model=model)
    for name in (None,"","\u3000",".hidden","..",".","_start","-start"," name._-9\u202f","a"*64,"a"*65,"a/b","a\\b","a b","a\u0000b"):
        yield dict(BASE,name=name)
    for name in (None,"","\u3000",".","..","...",".hidden","_start","-start"," a/b\\c  ","a b?c#d","a\u0000b","a"*96,"a"*97,"a"*95+"/z","X"*94+"\\z","/../foo"):
        yield dict(BASE,engine="embedding",model="bge-m3",name=name)
    for revision in (None,""," main ","foo/bar","foo\\bar","refs/heads/main","中/文"," / ","a"*256,"a"*257,".","..","a/.","a/..","a//b","/a","a/","\u0085","a\u0000b", "a\n"):
        yield dict(BASE,revision=revision)
    yield dict(BASE,model="a"*4096,name="synthetic")
    yield dict(BASE,model="a"*4097,name="synthetic")
    yield dict(BASE,model="/".join(["a"]*50),name="synthetic")
    yield dict(BASE,model="/".join(["a"]*51),name="synthetic")
    yield dict(BASE,model="bad/../repo",name="",revision="..")
    yield dict(BASE,model="bad/../repo",name="?",revision="..")
    yield dict(BASE,embedding_wrapper=True,model=None,engine="ignored")
    yield dict(BASE,embedding_wrapper=True,model="bge-small-zh-v1.5",name="portable/name",force=True,revision="tag/v1")
    yield dict(BASE,embedding_wrapper=True,model="org/模型",name="synthetic")
    yield dict(BASE,embedding_wrapper=True,model="",name="synthetic")
    yield dict(BASE,embedding_wrapper=True,model=None,name="a b",gate=None)
    yield dict(BASE,engine="Embedding",model="bge-m3",name="a b")
    yield dict(BASE,engine="embedding",model="bge-m3",name="a b")


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-snapshot-tuple-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
    holds=[dict(BASE,typed=False),dict(BASE,model=None),dict(BASE,embedding_wrapper=True,prior_wrapper_qualified=False),dict(BASE,engine="é"),dict(BASE,engine="not supported"),dict(BASE,engine="x"*65),dict(BASE,model="x"*8193),dict(BASE,name="x"*8193),dict(BASE,revision="x"*8193),dict(BASE,engine="embedding",model="org/模型"),dict(BASE,embedding_wrapper=True,name="模型")]
    assert run(C,holds)==[dict(ready=False,status=0,detail="fixture hold")]*len(holds)
    ignored=[dict(BASE,gate=None,engine="x"*8193),dict(BASE,engine="bogus",name="x"*8193),dict(BASE,model="",revision="x"*8193)]
    assert [r["status"] for r in run(C,ignored)]==[409,400,400]
    print(f"PASS {len(rows)} exact original typed snapshot tuple/errors, {len(holds)} conservative holds, {len(ignored)} precedence specimens; no filesystem or URL/model access")
if __name__=="__main__":main()
