#!/usr/bin/env python3
"""Original model snapshot finalization/rollback vs pure token simulation.
No file paths, actual rename/remove/inspection or model/runtime/network.
Operation success/failure injected, whole token changes only on success.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_model_finalize_virtual_test"
SRC=(REPO/"rust/src/subtitle_model_download_v1.rs").read_text()
a=SRC.index("        if exists {",SRC.index('        let backup = root.join(format!'))
b=SRC.index("        let actual = tokio::task::spawn_blocking",a)
FINAL=SRC[a:b]
FINAL=FINAL.replace("fs::rename(&dest, &backup).await?","state.backup_move(v)?")
FINAL=FINAL.replace("fs::rename(&staging, &dest).await","state.stage_move(v)")
FINAL=FINAL.replace("fs::rename(&backup, &dest).await","state.restore(v)")
FINAL=FINAL.replace("fs::remove_dir_all(&backup).await","state.backup_cleanup(v)")
a=b;b=SRC.index("        Ok(Json(",a)
INSPECT=SRC[a:b]
a=INSPECT.index("        let actual =");b=INSPECT.index("        .map_err(",a)
INSPECT=INSPECT[:a]+"        state.inspect(v)\n"+INSPECT[b:]
a=SRC.index("    if result.is_err() {",SRC.index("        let backup = root.join(format!"));b=SRC.index("\n}",a)
CLEAN=SRC[a:b].replace("fs::remove_dir_all(&staging).await","state.stage_cleanup(v)")
ORACLE='''use serde_json::{json,Value};use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Io,Unavailable(String)}
struct State{dest:u32,backup:bool,staging:bool,attempts:u32}
fn yes(v:&Value,k:&str)->bool{v[k]==json!(true)}
impl State{
 fn backup_move(&mut self,v:&Value)->Result<(),AppError>{self.attempts|=1;if yes(v,"backup_move_ok"){assert_eq!(self.dest,1);self.dest=0;self.backup=true;Ok(())}else{Err(AppError::Io)}}
 fn stage_move(&mut self,v:&Value)->Result<(),AppError>{self.attempts|=2;if yes(v,"stage_move_ok"){assert!(self.staging);assert_eq!(self.dest,0);self.staging=false;self.dest=2;Ok(())}else{Err(AppError::Io)}}
 fn restore(&mut self,v:&Value)->Result<(),AppError>{self.attempts|=4;if yes(v,"restore_ok"){assert!(self.backup);assert_eq!(self.dest,0);self.backup=false;self.dest=1;Ok(())}else{Err(AppError::Io)}}
 fn backup_cleanup(&mut self,v:&Value)->Result<(),AppError>{self.attempts|=8;if yes(v,"backup_cleanup_ok"){self.backup=false;Ok(())}else{Err(AppError::Io)}}
 fn inspect(&mut self,v:&Value)->Result<(),()>{self.attempts|=16;if yes(v,"inspect_ok"){Ok(())}else{Err(())}}
 fn stage_cleanup(&mut self,v:&Value)->Result<(),AppError>{self.attempts|=32;if yes(v,"stage_cleanup_ok"){self.staging=false;Ok(())}else{Err(AppError::Io)}}
}
fn original(v:&Value,state:&mut State)->Result<(),AppError>{
 let exists=yes(v,"prior_exists");
 let result=(|| -> Result<(),AppError>{
  if !yes(v,"prior_stream_ok"){return Err(AppError::Io);}
'''+FINAL+INSPECT+'''
  Ok(())
 })();
'''+CLEAN+'''
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();let mut s=State{dest:if yes(&v,"prior_exists"){1}else{0},backup:false,staging:true,attempts:0};let res=original(&v,&mut s);
 let (ready,status,detail)=match res{Ok(())=>(true,0,None),Err(AppError::Io)=>(false,500,Some("internal server error")),Err(AppError::Unavailable(msg))=>{assert_eq!(msg,"model size inspection failed");(false,502,Some("upstream temporarily unavailable"))}};
 println!("{}",json!({"dest":s.dest,"backup":s.backup,"staging":s.staging,"attempts":s.attempts,"ready":ready,"status":status,"detail":detail}));}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","PathBuf","tokio::","Uuid::","remove_dir_all","dir_bytes","rename("))
FIELDS=("prior_exists","prior_stream_ok","backup_move_ok","stage_move_ok","restore_ok","backup_cleanup_ok","inspect_ok","stage_cleanup_ok")

def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"))+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=20).splitlines()]

def main():
    rows=[dict(zip(FIELDS,flags)) for flags in itertools.product((False,True),repeat=len(FIELDS))]
    serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-model-finalize-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
    def lookup(**kwargs):
        flags={k:True for k in FIELDS};flags.update(kwargs);return b[rows.index(flags)]
    # Independent invariants: fresh success, installed new model survives late
    # inspection failure, old backup retained if restore/cleanup fails.
    assert lookup(prior_exists=False)["dest"]==2 and lookup(prior_exists=False)["attempts"]==18
    assert lookup()["dest"]==2 and lookup()["attempts"]==27 and lookup()["ready"]
    assert lookup(backup_move_ok=False)["dest"]==1 and lookup(backup_move_ok=False)["attempts"]==33
    assert lookup(stage_move_ok=False)["dest"]==1 and lookup(stage_move_ok=False)["attempts"]==39
    assert lookup(stage_move_ok=False,restore_ok=False)["backup"] and lookup(stage_move_ok=False,restore_ok=False)["dest"]==0
    assert lookup(backup_cleanup_ok=False)["backup"] and lookup(backup_cleanup_ok=False)["ready"]
    assert lookup(inspect_ok=False)["dest"]==2 and lookup(inspect_ok=False)["status"]==502 and lookup(inspect_ok=False)["attempts"]==59
    assert lookup(prior_stream_ok=False,stage_cleanup_ok=False)["staging"] and lookup(prior_stream_ok=False,stage_cleanup_ok=False)["attempts"]==32
    print(f"PASS {len(rows)} exact original virtual snapshot finalization/rollback progressions and 8 explicit invariants; no actual file or model operations")
if __name__=="__main__":main()
