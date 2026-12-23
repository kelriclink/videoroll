#!/usr/bin/env python3
"""Offline import shape oracle using the exact original Rust canonical body.
Requires compatible already-built serde_json rlib supplied explicitly.
No real credential material, canonical output, account, DB, or runtime.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import sys
import json
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_sau_import_policy_test"
SRC=(REPO/"rust/src/sau_check_native_v1.rs").read_text()
CANONICAL=SRC[SRC.index("fn canonical("):SRC.index("fn enabled(")]
CAP=SRC[SRC.index("const MAX_STATE:"):SRC.index("pub(crate) fn name(")]
ORACLE=r'''
use serde_json::{Value,json};
use std::io::Read;
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
''' + CAP + CANONICAL + r'''
fn main(){
    let mut bytes=Vec::new();
    std::io::stdin().take((MAX_STATE+1) as u64).read_to_end(&mut bytes).unwrap();
    match canonical(&bytes){
        Ok(_)=>print!("OK"),
        Err(AppError::Invalid(x))=>print!("ERR\n{}",x)
    }
}
'''
def call(binary,raw):
    return subprocess.check_output([str(binary)],input=raw,env={"PATH":os.environ["PATH"]})
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    assert lib.is_file() and lib.name.startswith("libserde_json-") and lib.suffix==".rlib"
    vectors=[
      b"",b" ",b"null",b"true",b"1",b"[]",b'"text"',b"{}",b'{"origins":[]}',
      b'{"cookies":[]}',b'{"cookies":[],"origins":[]}',b'{"cookies":[null,1,{},[]],"origins":[false]}',
      b'{"cookies":null}',b'{"cookies":{}}',b'{"cookies":true}',b'{"cookies":"x"}',
      b'{"cookies":[],"origins":null}',b'{"cookies":[],"origins":{}}',b'{"cookies":[],"origins":"x"}',
      b'{"cookies":[],"cookies":null}',b'{"cookies":null,"cookies":[]}',
      b'{"cookies":[],"origins":null,"origins":[]}',b'{"cookies":[],"origins":[],"origins":null}',
      b'{"cookies":[],"\\u0063ookies":null}',b'{"\\u0063ookies":[]}',b'{"cookies\\u0000":[]}',
      b'{"cookies":[],"cookies\\u0000":null}',b'{"cookies":[],"origins\\u0000":null}',
      b'{"cookies":[],"unknown":{"cookies":null}}',
      b'{"unknown":{"cookies":[]},"cookies":null}',
      b'{"cookies":[],"quoted":"[{}]\\\"\\\\"}',b'{"cookies":[],"x":"\\u0000"}',
      b'{"cookies":[],"x":"\\ud83d\\ude00"}',b'{"cookies":[],"x":"\\ud83d"}',b'{"cookies":[],"x":"\\udc00"}',
      b'{"cookies":[],"x":"\\udc00\\ud83d"}',b'{"cookies":[],"x":"\x00"}',
      b'{"cookies":[],"x":"\xff"}',b'{"cookies":[],"x":"\xc0\x80"}',
      b'{"cookies":[],"x":"\xed\xa0\x80"}',b'{"cookies":[],"x":"\xf4\x90\x80\x80"}',
      b'{"cookies":[],"x":"\xf0\x9f\x98\x80"}',
      b'\xef\xbb\xbf{"cookies":[]}',b'{"cookies":[]}//comment',b'{"cookies":[],}',
      b'{"cookies":[],"x":NaN}',b'{"cookies":[],"x":Infinity}',b'{"cookies":[],"x":+1}',
      b'{"cookies":[],"x":01}',b'{"cookies":[],"x":.1}',b'{"cookies":[],"x":1.}',
      b'{"cookies":[],"x":1e999}',b'{"cookies":[],"x":-1e999}',b'{"cookies":[],"x":1e-999}',
      b'{"cookies":[],"x":18446744073709551616}',b'{"cookies":[],"x":1.7976931348623157e308}',
      b'{"cookies":[],"x":1.7976931348623159e308}',b'{"cookies":[]} garbage',b'{"cookies":[]}\0',
      b'{"cookies":[}',b'{"cookies":}',b'{"cookies":[]',b'{"cookies":[]}}',
      b'{"cookies":[]}{}',b'{"cookies":[]}\t\r\n',
      '{"cookies":[],"x":"中文😀𐀀"}'.encode(), b'{"cookies":[],"x":-0.0}',
    ]
    for depth in (0,1,4,125,126,127,128,129,1000):
        vectors.append(b'{"cookies":[],"x":'+b'['*depth+b'0'+b']'*depth+b'}')
        vectors.append(b'{"cookies":[],"x":'+b'{"x":'*depth+b'0'+b'}'*depth+b'}')
    base=b'{"cookies":[]}'
    for size in (1048575,1048576,1048577,1049580):
        vectors.append(base+b' '*(size-len(base)))
        vectors.append(b' '*size)
    for variant in (None,False,1,"synthetic",[],[1],{}):
        for origins in (None,[],[{}],False,{},42):
            vectors.append(json.dumps({"cookies":variant,"origins":origins},ensure_ascii=False).encode())
    with tempfile.TemporaryDirectory(prefix="vr-sau-import-oracle-") as td:
        source=Path(td)/"oracle.rs";source.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={lib}","-L",f"dependency={lib.parent}","-o",str(rust)],check=True)
        for i,raw in enumerate(vectors):
            a,b=call(rust,raw),call(C,raw)
            assert a==b,(i,len(raw),raw[:100],a,b)
    print(f"PASS {len(vectors)} original Rust/C import shape vectors, only synthetic bytes and decision output")
if __name__=="__main__":main()
