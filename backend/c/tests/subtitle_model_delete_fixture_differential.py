#!/usr/bin/env python3
"""Actual original Rust FS admission without either deletion operation.
Only generated inert temporary files; no runtime settings, model paths,
credentials, database, HTTP or external access. Fingerprint all fixtures.
"""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_subtitle_model_delete_fixture_test"
WHISPER=(REPO/"rust/src/subtitle_models_v1.rs").read_text()
EMBEDDING=(REPO/"rust/src/subtitle_embedding_v1.rs").read_text()

def closure(src,entry,destructive):
    marker="tokio::task::spawn_blocking(move || -> AppResult<()> {"
    start=src.index(marker,src.index(entry))+len(marker)
    stop=src.index("\n    })",start)
    body=src[start:stop]
    assert body.count(destructive)==1
    body=body.replace(destructive,"hold()?;")
    assert "remove_dir" not in body and "remove_file" not in body
    return body

W=closure(WHISPER,"async fn remove_model(","fs::remove_dir_all(&path)?;")
E=closure(EMBEDDING,"async fn delete_model(","fs::remove_dir_all(candidate)?;")
ORACLE=r'''
#![allow(dead_code)]
use std::{fs,io,path::PathBuf};
enum AppError{Invalid(String),NotFound(String),Io(io::Error),Held}
impl From<io::Error> for AppError{fn from(e:io::Error)->Self{Self::Io(e)}}
type AppResult<T>=Result<T,AppError>;
fn hold()->AppResult<()>{Err(AppError::Held)}
fn whisper(root:PathBuf,name:String)->AppResult<()>{''' + W + r'''
}
fn embedding(root:PathBuf,name:String)->AppResult<()>{''' + E + r'''
}
fn main(){
 let args=std::env::args().collect::<Vec<_>>();
 let root=PathBuf::from(&args[1]).join(&args[2]);let name=args[4].clone();
 let result=match args[3].as_str(){"whisper"=>whisper(root,name),"embedding"=>embedding(root,name),_=>panic!("fixture only")};
 match result {
  Ok(())=>println!("200 {{\"deleted\":true}}"),
  Err(AppError::Held)=>println!("WOULD_REMOVE"),
  Err(AppError::Invalid(_))=>println!("400"),
  Err(AppError::NotFound(_))=>println!("404"),
  Err(AppError::Io(_))=>println!("500"),
 }
}
'''
assert "remove_dir" not in ORACLE and "remove_file" not in ORACLE

def call(exe,root,kind,mode,name):
    return subprocess.check_output([str(exe),str(root),kind,mode,name],text=True,timeout=5).strip()

def fingerprint(root):
    rows={}
    def visit(path):
        s=path.lstat();mode=stat.S_IFMT(s.st_mode)
        identity=(s.st_dev,s.st_ino,mode,s.st_mode&0o777,s.st_nlink,s.st_size,s.st_mtime_ns)
        if stat.S_ISLNK(mode):
            rows[str(path.relative_to(root))]=(identity,os.readlink(path))
        elif stat.S_ISDIR(mode):
            rows[str(path.relative_to(root))]=(identity,None)
            for child in sorted(path.iterdir()):visit(child)
        else:
            assert stat.S_ISREG(mode)
            rows[str(path.relative_to(root))]=(identity,path.read_bytes())
    visit(root)
    return rows

def main():
    with tempfile.TemporaryDirectory(prefix="vr-model-delete-",dir="/tmp") as tmp:
        top=Path(tmp);source=top/"oracle.rs";source.write_text(ORACLE);rust=top/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"-o",str(rust)],check=True)
        fixture=top/"fixture";fixture.mkdir(mode=0o700)
        (fixture/".vr-model-delete-fixture").write_text("synthetic-only")
        models=fixture/"models";models.mkdir()
        (models/"real-dir").mkdir();(models/"real-dir"/"canary.txt").write_text("inert do not delete")
        (models/"empty-dir").mkdir()
        (models/"plain.txt").write_text("inert regular file")
        (models/"link-dir").symlink_to("real-dir");(models/"link-file").symlink_to("plain.txt")
        (models/"dangling-link").symlink_to("missing")
        (models/"loop-link").symlink_to("loop-link")
        (fixture/"file-root").write_text("inert non-directory")
        (fixture/"alias-root").symlink_to("models");(fixture/"dangling-root").symlink_to("missing-root")
        (fixture/"absolute-root").symlink_to(models)
        (fixture/"loop-root").symlink_to("loop-root")
        outside=top/"outside";outside.mkdir();(outside/"real-dir").mkdir()
        (outside/"real-dir"/"canary.txt").write_text("inert outside fixture root")
        (fixture/"escape-root").symlink_to("../outside")
        # All data created above; code under test may only inspect it.
        before=(fingerprint(fixture),fingerprint(outside))
        both=[
            ("models","real-dir","WOULD_REMOVE"),("models","empty-dir","WOULD_REMOVE"),
            ("models","plain.txt","400"),("models","link-dir","400"),("models","link-file","400"),
            ("models","dangling-link","400"),("models","loop-link","400"),
            ("alias-root","real-dir","WOULD_REMOVE"),("alias-root","plain.txt","400"),
            ("alias-root","dangling-link","400"),("file-root","real-dir","500")
        ]
        n=0
        for mode in ("whisper","embedding"):
            absent='200 {"deleted":true}' if mode=="embedding" else "404"
            absent_root='200 {"deleted":true}' if mode=="embedding" else "500"
            cases=both+[("models","missing",absent),("alias-root","missing",absent),
                        ("missing-root","real-dir",absent_root),("dangling-root","real-dir",absent_root)]
            for kind,name,expected in cases:
                a=call(C,fixture,kind,mode,name);b=call(rust,fixture,kind,mode,name)
                assert a==b==expected,(kind,mode,name,a,b,expected);n+=1
            for kind,name,original in [
                ("absolute-root","real-dir","WOULD_REMOVE"),
                ("escape-root","real-dir","WOULD_REMOVE"),
                ("loop-root","real-dir","500")
            ]:
                assert call(rust,fixture,kind,mode,name)==original
                assert call(C,fixture,kind,mode,name)=="HELD"
            # Inputs to this core are already-qualified ASCII names.
            for bad in ("../outside","..",".hidden","bad/name","bad name","a"*65):
                assert call(C,fixture,"models",mode,bad)=="HELD"
        assert before==(fingerprint(fixture),fingerprint(outside))
        no_marker=top/"unmarked";no_marker.mkdir(mode=0o700)
        (no_marker/"models").mkdir()
        assert call(C,no_marker,"models","embedding","missing")=="HELD"
        print(f"PASS {n} actual original Rust/C read-only directory admission and absent no-op cases; 6 conservative root holds; invalid name/marker gates; inode/content/mtime fingerprints unchanged")
if __name__=="__main__":main()
