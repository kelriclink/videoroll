#!/usr/bin/env python3
"""Original Rust typed manifest/path/size source vs virtual C ledger.
No real model/files/network; synthetic responses assumed successful,
chunk *lengths*, and virtual create_new collisions independently modeled.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_embedding_manifest_fixture_test"
SRC=(REPO/"rust/src/subtitle_model_download_v1.rs").read_text()
TYPES=SRC[SRC.index("#[derive(Debug, Deserialize)]\nstruct Sibling"):SRC.index("fn model_repository(")]
SEG=SRC[SRC.index("fn segments("):SRC.index("fn make_url(")]
CAP=SRC[SRC.index("const MAX_REPO_BYTES:"):SRC.index("fn def_engine()")]
START=SRC.index("        for sibling in &manifest.siblings {")
DECLARE=SRC[SRC.index("            if let Some(size)",START):SRC.index("            let mut parts",START)]
ACTUAL=SRC[SRC.index("                total = total",START):SRC.index("                output.write_all",START)]
assert ACTUAL.count("chunk.len() as u64")==1
ACTUAL=ACTUAL.replace("chunk.len() as u64","chunk") # only lengths injected
ORACLE=r'''
#![allow(dead_code)]
use serde::Deserialize;
use serde_json::{Value,json};
use std::{collections::BTreeSet,io::Read};
enum AppError{Invalid(String),TooLarge(String),Virtual,Manifest}
type AppResult<T>=Result<T,AppError>;
''' + CAP + TYPES + SEG + r'''
fn run(m:&str,seq:&str)->AppResult<Value>{
 let manifest:Manifest=serde_json::from_str(m).map_err(|_|AppError::Manifest)?;
 if manifest.siblings.len()>MAX_FILES{return Err(AppError::TooLarge("Hugging Face model has too many files".into()));}
 let chunks:Vec<Vec<u64>>=serde_json::from_str(seq).map_err(|_|AppError::Manifest)?;
 assert_eq!(chunks.len(),manifest.siblings.len());
 let mut total=0u64;let mut files=Vec::new();let mut tree=BTreeSet::<String>::new();
 for (sibling,stream) in manifest.siblings.iter().zip(chunks){
   let filename=&sibling.rfilename;
   let _path=segments(filename)?;
''' + DECLARE + r'''
   // Synthetic virtual fresh stage (not original filesystem calls).
   if tree.iter().any(|p|p==filename||p.starts_with(&(filename.clone()+"/"))||filename.starts_with(&(p.clone()+"/"))){
      return Err(AppError::Virtual);
   }
   tree.insert(filename.clone());
   let before=total;
   for chunk in stream{
''' + ACTUAL + r'''
   }
   files.push(json!({"rfilename":filename,"size_bytes":total-before}));
 }
 Ok(json!({"files":files,"size_bytes":total}))
}
fn main(){
 let mut text=String::new();std::io::stdin().read_to_string(&mut text).unwrap();
 let v:Value=serde_json::from_str(&text).unwrap();
 match run(v["manifest"].as_str().unwrap(),v["chunks"].as_str().unwrap()){
  Ok(v)=>println!("{}",v),
  Err(AppError::Manifest)=>println!("manifest_invalid"),
  Err(AppError::Invalid(_))=>println!("path_invalid"),
  Err(AppError::Virtual)=>println!("virtual_collision"),
  Err(AppError::TooLarge(s))=>println!("{}",match s.as_str(){
      "model snapshot size overflow"=>"size_overflow",
      "Hugging Face model has too many files"=>"too_many_files",
      _=>"snapshot_limit"}),
 }
}
'''
CAP_BYTES=512*1024**3
U64=2**64-1

def call(exe,m,ch,*args):
    data=json.dumps({"manifest":m,"chunks":ch},ensure_ascii=False)
    return subprocess.check_output([str(exe),*args],input=data,text=True,timeout=10).strip()

def manifest(*rows):
    return json.dumps({"siblings":[{"rfilename":item} if isinstance(item,str) else item for item in rows]},ensure_ascii=False)

def main():
    serde_json=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    serde=Path(os.environ["VIDEOROLL_SERDE_RLIB"]).resolve()
    assert serde_json.is_file() and serde.is_file() and serde_json.parent==serde.parent
    with tempfile.TemporaryDirectory(prefix="vr-embedding-manifest-") as td:
        top=Path(td);source=top/"oracle.rs";source.write_text(ORACLE);rust=top/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={serde_json}",
            "--extern",f"serde={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        cases=[
            ("empty",manifest(),[]),
            ("zero",manifest("zero.txt"),[[]]),
            ("nested",manifest("dir/model.json","dir/文字.txt","dir/a.bin"),[[1,2],[3],[4,5]]),
            ("false-prefix",manifest("a","a-b","ab/c"),[[1],[2],[3]]),
            ("positional",'[[["a"],["b",null],["c",1]]]',[[2],[],[4]]),
            ("optional",manifest({"rfilename":"a","size":None},{"rfilename":"b","size":0}),[[1],[2]]),
            ("sizes-not-equal",manifest({"rfilename":"a","size":100},{"rfilename":"b","size":0}),[[1],[3,4]]),
            ("no-declared-sum",manifest({"rfilename":"a","size":CAP_BYTES},{"rfilename":"b","size":CAP_BYTES}),[[],[1]]),
            ("cap-success",manifest("a","b"),[[CAP_BYTES-1],[1]]),
            ("declared-cap",manifest({"rfilename":"a","size":CAP_BYTES+1}),[[]]),
            ("actual-cap",manifest("a"),[[CAP_BYTES+1]]),
            ("declared-prev-actual",manifest("a",{"rfilename":"b","size":CAP_BYTES}),[[1],[]]),
            ("actual-overflow",manifest("a","b"),[[1],[U64]]),
            ("declared-overflow",manifest("a",{"rfilename":"b","size":U64}),[[1],[]]),
            ("duplicate",manifest("a","a"),[[1],[1]]),
            ("prior-file-parent",manifest("a","a/b"),[[1],[1]]),
            ("prior-file-child",manifest("a/b","a"),[[1],[1]]),
            ("parent-prefix-order",manifest("a","a-b","a/b"),[[1],[2],[3]]),
            ("child-prefix-order",manifest("a/b","a-b","a"),[[1],[2],[3]]),
            ("declared-before-conflict",manifest("a",{"rfilename":"a","size":CAP_BYTES+1}),[[1],[]]),
            ("ignored", '{"siblings":[{"rfilename":"a","ignored":1e309}],"unknown":1e309}',[[1]]),
            ("known-duplicate",'{"siblings":[{"rfilename":"a","size":null,"size":1}]}',[[1]]),
            ("duplicate-siblings",'{"siblings":[],"siblings":[]}',[]),
            ("null-siblings",'{"siblings":null}',[]),
            ("missing-siblings",'{}',[]),
            ("missing-name",'{"siblings":[{"size":1}]}',[[]]),
            ("wrong-name",'{"siblings":[{"rfilename":1}]}',[[]]),
            ("negative-size",'{"siblings":[{"rfilename":"a","size":-1}]}',[[]]),
            ("negative-zero",'{"siblings":[{"rfilename":"a","size":-0}]}',[[]]),
            ("float-size",'{"siblings":[{"rfilename":"a","size":1.0}]}',[[]]),
            ("string-size",'{"siblings":[{"rfilename":"a","size":"1"}]}',[[]]),
            ("oversize-u64",'{"siblings":[{"rfilename":"a","size":18446744073709551616}]}',[[]]),
            ("extra-root-positional",'[[],null]',[]),
            ("extra-item-positional",'[[["a",null,4]]]',[[]]),
            ("syntax",'{"siblings": [}',[]),
        ]
        for i,path in enumerate(["","/a","a/","a//b",".","a/..","a/./b","a\\b","nul\x00text","c\x1f.txt",
                                "control\u0085.txt","/".join(["x"]*51),"a"*4097]):
            cases.append((f"path-{i}",manifest(path),[[]]))
        for label,m,ch in cases:
            seq=json.dumps(ch)
            a=call(C,m,seq);b=call(rust,m,seq)
            if b.startswith("{"):assert json.loads(a)==json.loads(b),(label,a,b)
            else:assert a==b,(label,a,b)
        # Conservative fixture caps / malformed injected stream are not
        # original wire/FS outcomes. No attacker-sized byte allocation.
        assert call(C,manifest(*["a"]*4097),json.dumps([[]]*4097))=="fixture_hold"
        assert call(C,manifest("a"),json.dumps([[0]*65537]))=="fixture_hold"
        assert call(C,manifest("a"),"[]")=="fixture_hold"
        assert call(C,manifest("a"),'[["1"]]')=="fixture_hold"
        assert call(C,manifest("a"),"[[1]]","cancel")=="cancelled"
        print(f"PASS {len(cases)} exact source-derived Rust/C typed manifest/path/virtual collision/512GiB arithmetic cases; synthetic bounds/cancel, no actual FS or transport")
if __name__=="__main__":main()
