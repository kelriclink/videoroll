#!/usr/bin/env python3
"""Dormant incremental multipart raw archive receiver vs extracted Rust.

Actual original receive() + multer on synthetic chunk streams. No HTTP
listener, DB, config side effect, or production files. Only own temp dirs.
The C-only 512MiB edge generator writes synthetic repeating blocks without a
giant body buffer, then verifies/cleans the receiver's archive.
"""
import hashlib
import json
import os
import pathlib
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_DICTIONARY_CORE_TEST",ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_import_core_test"))
BOUNDARY="vr-stream-boundary"
MEDIA="multipart/form-data; boundary="+BOUNDARY

def source():
    t=(ROOT/"rust/src/subtitle_dictionary_import_v1.rs").read_text()
    constants=t[t.index("const MAX_UPLOAD"):t.index("fn enabled()")]
    safe=t[t.index("fn safe_filename"):t.index("fn slug(")]
    receive=t[t.index("struct Upload"):t.index("async fn persist")]
    return """
use chrono::Utc;
use futures_util::stream;
use sha2::{Digest,Sha256};
use std::{collections::HashMap,path::PathBuf};
use tokio::{fs,io::AsyncWriteExt};
use uuid::Uuid;
use serde_json::json;
use bytes::Bytes;
type Multipart=multer::Multipart<'static>;
#[derive(Debug)]
enum AppError { Invalid(String), TooLarge(String), Io(std::io::Error) }
impl From<std::io::Error> for AppError { fn from(e:std::io::Error)->Self{Self::Io(e)} }
type AppResult<T>=Result<T,AppError>;
"""+constants+safe+receive+"""
#[tokio::main(flavor="current_thread")]
async fn main(){
    let args:Vec<String>=std::env::args().collect();
    let raw=std::fs::read(&args[1]).unwrap();let n:usize=args[3].parse().unwrap();
    let chunks=raw.chunks(n).map(|b|Ok::<Bytes,std::io::Error>(Bytes::copy_from_slice(b))).collect::<Vec<_>>();
    let multipart=Multipart::new(stream::iter(chunks),args[2].clone());
    match receive(multipart).await{
        Ok(u)=>println!("{}",json!({"filename":u.filename,"archive_path":u.path.to_string_lossy(),"bytes":u.bytes,"sha256":u.hash,"fields":u.fields})),
        Err(AppError::Invalid(s))=>println!("ERR:400:{s}"),
        Err(AppError::TooLarge(s))=>println!("ERR:413:{s}"),
        Err(AppError::Io(e))=>println!("ERR:500:{e}"),
    }
}
"""
def form(parts,boundary=BOUNDARY):
    out=bytearray()
    for name,filename,data in parts:
        out.extend(f"--{boundary}\r\nContent-Disposition: form-data".encode())
        if name is not None:out.extend(f'; name="{name}"'.encode())
        if filename is not None:out.extend(f'; filename="{filename}"'.encode())
        out.extend(b"\r\n")
        if filename is not None:out.extend(b"Content-Type: application/octet-stream\r\n")
        out.extend(b"\r\n");out.extend(data);out.extend(b"\r\n")
    out.extend(f"--{boundary}--\r\n".encode());return bytes(out)
def decode(text):
    if text.startswith("ERR:"):
        _,status,detail=text.strip().split(":",2);return int(status),detail
    return 200,json.loads(text)
def files(root):
    return [x for x in root.rglob("*") if x.is_file()]
def validate(root,result):
    status,body=result
    if status!=200:
        assert not files(root),(status,body,files(root))
        return None
    path=pathlib.Path(body["archive_path"])
    assert path.resolve().is_relative_to((root/"imports").resolve())
    assert files(root)==[path],files(root)
    raw=path.read_bytes()
    assert hashlib.sha256(raw).hexdigest()==body["sha256"] and len(raw)==body["bytes"]
    assert path.is_file()
    return {k:v for k,v in body.items() if k!="archive_path"},path.name,raw

def main():
    # Keep the actual 512MiB edge archive on the project build filesystem,
    # rather than a potentially memory-backed /tmp.
    scratch=ROOT/"backend/c/.deps";scratch.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vr-dict-receiver-",dir=scratch) as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir();(p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="dictionary-receiver-oracle"\nversion="0.0.0"\nedition="2021"\n'
          '[dependencies]\nserde_json="=1.0.154"\nmulter="=3.1.0"\nbytes="=1.12.2"\nfutures-util="=0.3.34"\n'
          'tokio={version="=1.54.1",features=["rt","macros","fs","io-util"]}\nchrono="=0.4.45"\n'
          'uuid={version="=1.29.3",features=["v4"]}\nsha2="=0.10.9"\nhex="=0.4.3"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=240)
        oracle=p/"target/debug/dictionary-receiver-oracle";fixture=p/"wire.dat";count=0
        def run_c(root,raw,chunk=8191,mode="none",media=MEDIA,gate="true"):
            root.mkdir(parents=True)
            e=dict(os.environ,VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
            return decode(subprocess.check_output([str(C),"receive-stream",str(root),media,str(chunk),mode],
                                                   input=raw,env=e,text=False,timeout=45).decode())
        def pair(raw,status,chunk=8191,detail=True):
            nonlocal count
            count+=1;cr=p/f"c{count}";rr=p/f"r{count}";rr.mkdir()
            fixture.write_bytes(raw)
            r=decode(subprocess.check_output([str(oracle),str(fixture),BOUNDARY,str(chunk)],
                      env=dict(os.environ,SUBTITLE_DICTIONARY_DATA_DIR=str(rr)),text=True,timeout=45))
            c=run_c(cr,raw,chunk)
            assert r[0]==c[0]==status,(count,chunk,status,r,c,raw[:150])
            if status==200:assert validate(rr,r)==validate(cr,c),(count,r,c)
            else:
                validate(rr,r);validate(cr,c)
                if detail:assert r[1]==c[1],(count,r,c)
        basic=form([("name",None,b"first"),("file","../../escape.csv",b"\0\xff\r\n--vr-stream-boundarY\r\nbye"),
                    ("name",None,b"last"),("source_lang",None,b"en"),("unknown",None,b"x\0y")])
        for chunk in (1,2,3,7,13,73,74,75,8191,65536):pair(basic,200,chunk)
        for filename in ("C:\\x\\term.csv","../../攻击 test.csv","",None,".hidden","a b;c.csv","---"):
            pair(form([("file",filename,b"a,b\n"),("format_name",None,b"csv")]),200,1)
        pair(form([("file","empty.csv",b"")]),200,1)
        pair(form([("file","x.csv",b"x,y\n")])[:-2],200,1)
        pair(form([("file","x.csv",b"x,y\n"),("u",None,b"a"*8192)]),200,8191)
        pair(form([("file","x.csv",b"x,y\n")]+[(str(i),None,b"x") for i in range(128)]),200,73)
        pair(form([(None,None,b"unnamed"),("file","x.csv",b"x,y")]),200,3)
        # Raw binary file >2MiB and many near delimiters; no file decode.
        raw=(bytes(range(256))+b"\r\n--vr-stream-boundarY"+b"\r")*10000
        assert len(raw)>2*1024*1024
        pair(form([("file","large.jsonl",raw),("format_name",None,b"unknown")]),200,65536)
        pair(form([("file","large.jsonl",raw),("format_name",None,b"unknown")]),200,8191)
        # Receive succeeds even with config-invalid fields, later config
        # validation must not delete the already published archive.
        cr=p/"retention";r=run_c(cr,form([("file","x.csv",b"x,y"),("format_name",None,b"unknown")]))
        assert r[0]==200;path=pathlib.Path(r[1]["archive_path"])
        verdict=subprocess.check_output([str(C),"config",r[1]["filename"]],input=json.dumps(r[1]["fields"]).encode(),text=False).decode()
        assert verdict.startswith("ERR:") and path.read_bytes()==b"x,y"
        # Original receive failure cleanup, including file already read then
        # malformed later field. No final or temp files left in either root.
        pair(form([("x",None,b"no file")]),400,1)
        pair(form([("file","a.csv",b"one"),("file","b.csv",b"two")]),400,2)
        pair(form([("file","a.csv",b"one"),("bad",None,b"\xff")]),400,3)
        pair(form([("file","a.csv",b"one"),("bad",None,b"x"*8193)]),413,13)
        pair(basic[:-10],400,7,detail=False)
        # Original multer stops after the final '--' and accepts arbitrary
        # epilogue (including incomplete CRLF); the C bounded worker follows
        # the prior strict canonical receive policy and never accepts that
        # trailing or preamble data. Verify divergence explicitly.
        for i,raw in enumerate((basic[:-1],basic+b"epilogue",b"preamble\r\n"+basic)):
            rr=p/f"diverge-r{i}";rr.mkdir();cr=p/f"diverge-c{i}"
            fixture.write_bytes(raw)
            original=decode(subprocess.check_output([str(oracle),str(fixture),BOUNDARY,"7"],
                      env=dict(os.environ,SUBTITLE_DICTIONARY_DATA_DIR=str(rr)),text=True,timeout=45))
            native=run_c(cr,raw,7)
            assert original[0]==200 and native[0]==400,(i,original,native)
            validate(rr,original);validate(cr,native)
        # C-only strict canonical/field-count/header limits, gate and cancel.
        failcases=[(b"preamble\r\n"+basic,400,"none",MEDIA,"true"),
                   (basic+b"epilogue",400,"none",MEDIA,"true"),
                   (form([("file","x.csv",b"x")]+[(str(i),None,b"x") for i in range(129)]),413,"none",MEDIA,"true"),
                   (form([("file","x"*8200,b"x")]),413,"none",MEDIA,"true"),
                   (basic,400,"none","application/json","true"),
                   (basic,409,"none",MEDIA,"false"),
                   (basic,503,"pre_cancel",MEDIA,"true"),
                   (form([("file","x.csv",b"x"*200000)]),503,"cancel:65536",MEDIA,"true"),
                   (form([("file","x.csv",b"x"*200000)]),503,"abort:65536",MEDIA,"true")]
        for i,(raw,status,mode,media,gate) in enumerate(failcases):
            root=p/f"fail{i}";result=run_c(root,raw,8191,mode,media,gate)
            assert result[0]==status,(i,result)
            validate(root,result)
        outside=p/"outside";outside.mkdir();(outside/"sentinel").write_text("unchanged")
        root=p/"symlink-root";root.mkdir();(root/"imports").symlink_to(outside,target_is_directory=True)
        e=dict(os.environ,VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="true")
        result=decode(subprocess.check_output([str(C),"receive-stream",str(root),MEDIA,"17","none"],input=basic,env=e).decode())
        assert result[0]==500 and list(outside.iterdir())==[outside/"sentinel"] and (outside/"sentinel").read_text()=="unchanged"
        print(f"PASS {count} exact extracted Rust multer/C receiver chunk cases, config-invalid retention, canonical/limits/cancel/abort/symlink guards")
        # Exact original upload file cap. Actual synthetic writes only,
        # generated in a 64KiB buffer. Verify accepted 512MiB, remove own
        # archive immediately, then +1 rejection/cleanup.
        limit=512*1024*1024
        valid=p/"limit-valid";valid.mkdir()
        r=decode(subprocess.check_output([str(C),"receive-limit",str(valid),str(limit)],env=e,timeout=150).decode())
        assert r[0]==200,r
        path=pathlib.Path(r[1]["archive_path"]);assert path.stat().st_size==r[1]["bytes"]==limit
        digest=hashlib.sha256();block=b"x"*65536
        for _ in range(limit//len(block)):digest.update(block)
        assert digest.hexdigest()==r[1]["sha256"] and files(valid)==[path]
        path.unlink()
        invalid=p/"limit-invalid";invalid.mkdir()
        r=decode(subprocess.check_output([str(C),"receive-limit",str(invalid),str(limit+1)],env=e,timeout=150).decode())
        assert r==(413,"dictionary upload exceeds 512 MiB") and not files(invalid),r
        print("PASS exact 512MiB synthetic raw archive accepted, +1 rejected and temp removed; read-only receipt fd hash verified")
if __name__=="__main__":main()
