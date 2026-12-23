#!/usr/bin/env python3
"""Synthetic-only Rust/C canonical subset equality. Never input real state.
Rust reference emits canonical bytes into a private subprocess pipe; Python
hashes them and compares only fingerprint/length. No canonical text logged.
"""
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
from sau_import_policy_differential import ORACLE,REPO

C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_sau_canonical_policy_test"
RUST_ORACLE=ORACLE.replace('Ok(_)=>print!("OK"),',r'Ok(s)=>print!("OK\n{}",s),')
assert RUST_ORACLE!=ORACLE
ENV={"PATH":os.environ["PATH"]}
def invoke(binary,raw):
    return subprocess.check_output([str(binary)],input=raw,env=ENV)
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    assert lib.is_file() and lib.name.startswith("libserde_json-") and lib.suffix==".rlib"
    supported=[
        b'{"cookies":[]}',b'{"cookies":[],"origins":[]}',b' { "origins": [] , "cookies" : [] } ',
        b'{"z":1,"cookies":[],"a":{"z":2,"a":3}}',
        b'{"cookies":[{"z":1,"a":2,"z":3}],"x":{"\\u0061":1,"a":2}}',
        b'{"cookies":null,"cookies":[],"origins":null,"origins":[]}',
        b'{"cookies":[],"origins\\u0000":null}',
        b'{"cookies":[],"z":1,"z":2,"a":3}',
        b'{"cookies":[],"x":0,"y":-1,"w":18446744073709551615,"u":-9223372036854775808}',
        b'{"cookies":[true,false,null,[],{}]}',
        b'{"cookies":[],"x":"\\/\\\\\\\""}',
        json.dumps({"cookies":[],"x":"".join(chr(c) for c in range(32))},ensure_ascii=False).encode(),
        json.dumps({"cookies":[],"x":"中文/😀"+chr(0x2028)+chr(0x2029), "é":1,"A":2,"a":3,"𐀀":4,"中":5,"\x00":6},ensure_ascii=False).encode(),
        b'{"cookies":[],"x":"\\ud83d\\ude00","\\u0061":1,"a":2}',
        b'{"cookies":[],"x":{"a":1,"aa":2,"a\\u0000":3,"a\\u0000a":4}}',
        b'{"cookies":[],"x":'+b'['*126+b'0'+b']'*126+b'}',
        b'{"cookies":[],"x":'+b'{"x":'*126+b'0'+b'}'*126+b'}',
    ]
    base=b'{"cookies":[]}'
    for n in (1048575,1048576):supported.append(base+b' '*(n-len(base)))
    # Large dense arrays and many ordered/duplicate keys stress bounded buffers.
    supported.append(b'{"cookies":['+b'0,'*500000+b'1]}')
    supported.append(b'{"cookies":[],'+b'"x":0,'*150000+b'"x":1}')
    rng=random.Random(20261223)
    def value(depth=0):
        if depth>=4:return rng.choice([None,True,False,0,-1,"dummy","中文","\x00",2**64-1,-2**63])
        t=rng.randrange(5)
        if t==0:return [value(depth+1) for _ in range(rng.randrange(4))]
        if t==1:return {rng.choice(["z","a","aa","中","\x00a","😀"]):value(depth+1) for _ in range(rng.randrange(5))}
        return rng.choice([None,True,False,rng.randint(-1000,1000),"synthetic","\n","𐀀"])
    for _ in range(100):
        obj={"cookies":[value()],"nested":value(),"origins":[value()]} if rng.randrange(2) else {"z":value(),"cookies":[value()],"a":value()}
        supported.append(json.dumps(obj,ensure_ascii=bool(rng.randrange(2))).encode())
    unsupported=[b'{"cookies":[],"x":'+n+b'}' for n in
                 (b'-0',b'1.0',b'1e0',b'1e20',b'0.1',b'18446744073709551616',b'-9223372036854775809',b'1e999',b'1e-999',b'1.7976931348623157e308')]
    unsupported.extend((b'{"cookies":[],"x":1.0,"x":1}',b'{"cookies":[1e20],"cookies":[]}',b'{"cookies":[],"x":{"y":1.2,"y":0}}'))
    rejected=[b'',b'{}',b'[]',b'{"cookies":null}',b'{"cookies":[],"origins":null}',b'{"cookies":[],"x":"\xff"}',
              b'{"cookies":[],"x":"\\ud800"}',b'{"cookies":[],"x":"\x00"}',b'{"cookies":[]}{}',
              b'{"cookies":[],"x":01}',b'{"cookies":[],"x":NaN}',b'{"cookies":[],"x":+1}',b'{"cookies":[],"x":1.}',
              b'{"cookies":[],"x":'+b'['*127+b'0'+b']'*127+b'}',base+b' '*(1048577-len(base))]
    with tempfile.TemporaryDirectory(prefix="vr-sau-canonical-oracle-") as td:
        source=Path(td)/"oracle.rs";source.write_text(RUST_ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={lib}","-L",f"dependency={lib.parent}","-o",str(rust)],check=True)
        for i,raw in enumerate(supported):
            a=invoke(rust,raw);assert a.startswith(b"OK\n"),("Rust rejected synthetic case",i)
            canonical=a[3:]
            expected=f"OK {len(canonical)} {hashlib.sha256(canonical).hexdigest()}".encode()
            actual=invoke(C,raw)
            assert actual==expected,("canonical length/fingerprint mismatch",i,len(raw),actual,expected)
        for i,raw in enumerate(unsupported):
            assert invoke(C,raw)==b"UNSUPPORTED",("unsupported not fail-closed",i)
        for i,raw in enumerate(rejected):
            assert invoke(rust,raw).startswith(b"ERR\n"),("Rust accepted rejected fixture",i)
            assert invoke(C,raw)==b"REJECTED",("C rejected fixture status changed",i)
    pairs=[('{"cookies":[]}','{"origins":[],"cookies":[]}',b"OK equal"),
           ('{"cookies":[{"z":1,"a":2}]}','{"cookies":[{"a":2,"z":1}]}',b"OK equal"),
           ('{"cookies":[1,2]}','{"cookies":[2,1]}',b"OK different"),
           ('{"cookies":[],"x":1,"x":2}','{"cookies":[],"x":2}',b"OK equal"),
           ('{"cookies":[],"x":1.2}','{"cookies":[],"x":1.2}',b"UNSUPPORTED"),
           ('{}','{"cookies":[]}',b"REJECTED")]
    for a,b,expected in pairs:
        left,right=a.encode(),b.encode()
        actual=subprocess.check_output([str(C),"compare"],input=len(left).to_bytes(4,"big")+left+right,env=ENV)
        assert actual==expected,("equality result mismatch",expected,actual)
    print(f"PASS {len(supported)} exact synthetic canonical digest/length, {len(unsupported)} fail-closed numeric cases, {len(rejected)} rejected, {len(pairs)} exact equality decisions")
if __name__=="__main__":main()
