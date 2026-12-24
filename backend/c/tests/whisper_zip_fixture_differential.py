#!/usr/bin/env python3
"""Only private inert-text ZIP fixtures and original source extractor.
No model storage, network, service, package install or database.
"""
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import warnings
import zipfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_whisper_zip_fixture_test"
ZIP_SRC=(REPO/"rust/src/subtitle_model_zip_v1.rs").read_text()
MODELS_SRC=(REPO/"rust/src/subtitle_models_v1.rs").read_text()
DIR_BYTES=MODELS_SRC[MODELS_SRC.index("pub(crate) fn dir_bytes("):MODELS_SRC.index("async fn list_models()")]
ORACLE=r'''
#![allow(dead_code)]
use std::{io,path::Path};
#[derive(Debug)]
pub enum AppError{Invalid(String),TooLarge(String),Io(io::Error)}
impl From<io::Error> for AppError{fn from(e:io::Error)->Self{Self::Io(e)}}
pub type AppResult<T>=Result<T,AppError>;
mod original{
''' + ZIP_SRC + r'''
}
mod model{
use std::{fs,path::Path as FilePath};
''' + DIR_BYTES + r'''
}
fn main(){
 let args=std::env::args().collect::<Vec<_>>();
 let root=Path::new(&args[1]);
 match original::extract(&root.join("input.zip"),&root.join("extracted")){
   Ok(())=>println!("OK {}",model::dir_bytes(&root.join("extracted"))),
   Err(_)=>println!("HOLD"),
 }
}
'''
def compile_oracle(root):
    zip_rlib=Path(os.environ["VIDEOROLL_ZIP_RLIB"]).resolve()
    uuid_rlib=Path(os.environ["VIDEOROLL_UUID_RLIB"]).resolve()
    bz2=Path(os.environ["VIDEOROLL_BZIP2_NATIVE_DIR"]).resolve()
    assert zip_rlib.is_file() and uuid_rlib.is_file() and zip_rlib.parent==uuid_rlib.parent
    assert (bz2/"libbz2.a").is_file()
    source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
    subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"zip={zip_rlib}",
        "--extern",f"uuid={uuid_rlib}","-L",f"dependency={zip_rlib.parent}",
        "-L",f"native={bz2}","-o",str(rust)],check=True)
    return rust

def root_at(top,name):
    p=top/name;p.mkdir(mode=0o700)
    (p/".vr-whisper-zip-fixture").write_text("synthetic-only")
    return p

def archive(path,members,compression=zipfile.ZIP_STORED,force64=False,central64=False):
    before=zipfile.ZIP64_LIMIT
    try:
        if central64:zipfile.ZIP64_LIMIT=1
        with warnings.catch_warnings():
            warnings.simplefilter("ignore",UserWarning)
            with zipfile.ZipFile(path,"w",compression=compression,allowZip64=True) as z:
                for name,payload in members:
                    if force64:
                        zi=zipfile.ZipInfo(name)
                        zi.compress_type=compression
                        with z.open(zi,"w",force_zip64=True) as f:f.write(payload)
                    else:z.writestr(name,payload)
    finally:zipfile.ZIP64_LIMIT=before

def tree(root):
    if not root.exists():return None
    rows={}
    for path in sorted(root.rglob("*")):
        assert not path.is_symlink()
        rows[path.relative_to(root).as_posix()]=None if path.is_dir() else path.read_bytes()
    return rows

def call(exe,root,*args):
    return subprocess.check_output([str(exe),str(root),*args],text=True,timeout=15).strip()

def paired(top,rust,index,create,expected,existing=False):
    c=root_at(top,f"c-{index}");r=root_at(top,f"r-{index}")
    create(c/"input.zip")
    shutil.copyfile(c/"input.zip",r/"input.zip")
    before=(c/"input.zip").read_bytes()
    if existing:
        for root in (c,r):
            (root/"extracted").mkdir()
            (root/"extracted"/"untouched.txt").write_text("synthetic existing output")
    a=call(C,c);b=call(rust,r)
    at=tree(c/"extracted");bt=tree(r/"extracted")
    if expected=="success":
        assert a.startswith("OK ") and a==b and at==bt,(index,a,b,at,bt)
    elif expected=="fail":
        assert a.startswith("HOLD") and b.startswith("HOLD") and at==bt,(index,a,b,at,bt)
        if not existing:assert at is None
    elif expected=="conservative":
        assert b.startswith("OK ") and (a.startswith("HOLD") and at is None or a==b and at==bt),(index,a,b,at,bt)
    else:raise AssertionError(expected)
    assert not (c/".vr-extract-stage").exists()
    assert not list(r.glob(".extracted.extract-*"))
    assert (c/"input.zip").read_bytes()==before and (r/"input.zip").read_bytes()==before
    if existing:assert at=={"untouched.txt":b"synthetic existing output"}==bt
    return a,b

def main():
    with tempfile.TemporaryDirectory(prefix="vr-whisper-zip-",dir="/tmp") as tmp:
        top=Path(tmp);rust=compile_oracle(top)
        data=[("folder/",b""),("folder/alpha.txt",b"synthetic alpha\n"),("beta.txt",b"synthetic beta\n"),("empty.txt",b"")]
        cases=[
            ("stored",lambda p:archive(p,data),"success",False),
            ("deflate",lambda p:archive(p,data,zipfile.ZIP_DEFLATED),"success",False),
            ("zip64-local",lambda p:archive(p,data,zipfile.ZIP_DEFLATED,force64=True),"success",False),
            ("zip64-central",lambda p:archive(p,data,zipfile.ZIP_STORED,central64=True),"success",False),
            ("slash",lambda p:archive(p,[("folder\\item.txt",b"synthetic slash")]),"success",False),
            ("normalized-duplicate",lambda p:archive(p,[("folder/item.txt",b"first"),("folder\\item.txt",b"last")]),"success",False),
            ("raw-duplicate",lambda p:archive(p,[("dup.txt",b"first"),("dup.txt",b"last")]),"conservative",False),
            ("empty-archive",lambda p:archive(p,[]),"success",False),
            ("whitespace-hold",lambda p:archive(p,[("a b.txt",b"synthetic")]),"conservative",False),
            ("unicode-hold",lambda p:archive(p,[("中文.txt",b"synthetic")]),"conservative",False),
            ("destination-exists",lambda p:archive(p,data),"fail",True),
            ("file-dir-collision",lambda p:archive(p,[("a",b"synthetic"),("a/b.txt",b"synthetic")]),"fail",False),
            ("nested-dot",lambda p:archive(p,[("a/./b.txt",b"synthetic")]),"fail",False),
            ("traversal",lambda p:archive(p,[("../do-not-create.txt",b"synthetic")]),"fail",False),
            ("backslash-traversal",lambda p:archive(p,[("a\\..\\outside.txt",b"synthetic")]),"fail",False),
            ("absolute",lambda p:archive(p,[("/synthetic-no-file.txt",b"synthetic")]),"fail",False),
            ("double-slash",lambda p:archive(p,[("a//b.txt",b"synthetic")]),"fail",False),
            ("invalid",lambda p:p.write_bytes(b"not an archive"),"fail",False),
        ]
        def damaged(p):
            archive(p,[("first.txt",b"first synthetic"),("second.txt",b"CRC synthetic marker")])
            raw=p.read_bytes();assert raw.count(b"CRC synthetic marker")==1
            p.write_bytes(raw.replace(b"CRC synthetic marker",b"xRC synthetic marker"))
        def nul(p):
            archive(p,[("nul!name.txt",b"synthetic")])
            raw=p.read_bytes();assert raw.count(b"nul!name.txt")==2
            p.write_bytes(raw.replace(b"nul!name.txt",b"nul\0name.txt"))
        def symlink(p):
            zi=zipfile.ZipInfo("link.txt")
            zi.create_system=3;zi.external_attr=(stat.S_IFLNK|0o777)<<16
            archive(p,[("first.txt",b"first synthetic"),(zi,b"never-open.txt")])
        cases += [("crc",damaged,"fail",False),("nul",nul,"fail",False),("symlink",symlink,"fail",False)]
        for index,create,expected,existing in cases:
            a,b=paired(top,rust,index,create,expected,existing)
            print(index,a,b,flush=True)
        # Fixture-specific guards do not invoke real Rust or large actual
        # model archive extraction. No original parity claimed for caps.
        for name,create,code in [
            ("wire-cap",lambda p:p.write_bytes(b"x"*(8*1024*1024+1)),2),
            ("expanded-cap",lambda p:archive(p,[("a.txt",b"x"*(32*1024*1024+1))],zipfile.ZIP_DEFLATED),2),
            ("entry-cap",lambda p:archive(p,[(f"n{i}.txt",b"x") for i in range(1025)]),2)]:
            c=root_at(top,name);create(c/"input.zip")
            assert call(C,c)==f"HOLD {code}" and tree(c/"extracted") is None and not (c/".vr-extract-stage").exists()
        c=root_at(top,"cancel");archive(c/"input.zip",data)
        assert call(C,c,"cancel")=="HOLD 5" and not (c/"extracted").exists()
        (c/".vr-extract-stage").mkdir();(c/".vr-extract-stage"/"sentinel.txt").write_text("existing")
        assert call(C,c)=="HOLD 3" and tree(c/".vr-extract-stage")=={"sentinel.txt":b"existing"}
        (c/".vr-whisper-zip-fixture").unlink()
        assert call(C,c)=="HOLD 3" and tree(c/".vr-extract-stage")=={"sentinel.txt":b"existing"}
        assert not (top/"do-not-create.txt").exists()
    print(f"PASS {len(cases)} actual original Rust/C synthetic ZIP cases (3 conservative), private caps/cancel/collision/marker guards")
if __name__=="__main__":main()
