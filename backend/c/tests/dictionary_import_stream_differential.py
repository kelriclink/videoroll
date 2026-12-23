#!/usr/bin/env python3
"""Dormant fd streaming line parser vs exact extracted Rust source.

Tests large synthetic archives and partial emission on a late error. No DB,
HTTP route, or real files. Test Sender writes each original Draft immediately
like a channel receiver, avoiding a giant in-memory aggregate.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=Path(os.environ.get("VIDEOROLL_C_DICTIONARY_CORE_TEST",ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_import_core_test"))

def source():
    t=(ROOT/"rust/src/subtitle_dictionary_parse_v1.rs").read_text()
    draft=t[t.index("#[derive(Debug, Clone, Default)]"):t.index("pub fn normalize")].replace("Debug, Clone, Default","Debug, Clone, Default, serde::Serialize",1)
    compact=t[t.index("pub fn compact"):t.index("fn parse_cedict")]
    base=""
    nonempty=""
    parsers=t[t.index("fn parse_cedict"):t.index("fn xml_lang")]
    return """
use serde_json::{Value,json};
use std::{collections::HashMap,fs::File,io::{BufRead,BufReader},path::Path,cell::Cell,marker::PhantomData};
struct Sender<T>{count:Cell<u64>,kind:PhantomData<T>}
impl Sender<Result<Draft,String>>{
    fn blocking_send(&self,value:Result<Draft,String>)->Result<(),()> {
        println!("{}",serde_json::to_string(&value.unwrap()).unwrap());
        self.count.set(self.count.get()+1);Ok(())
    }
}
"""+draft+compact+base+nonempty+parsers+"""
fn main(){
    let args:Vec<String>=std::env::args().collect();
    let defaults=Defaults{source_lang:args[2].clone(),target_lang:args[3].clone(),domain:args[4].clone()};
    let tx=Sender{count:Cell::new(0),kind:PhantomData};
    let path=Path::new(&args[5]);
    let result=if args[1]=="cedict"||args[1]=="cc-cedict"{parse_cedict(path,&defaults,&tx)}
               else if args[1]=="csv"||args[1]=="ecdict"{parse_delimited(path,b',',&defaults,&tx)}
               else if args[1]=="tsv"||args[1]=="tab"{parse_delimited(path,b'\\t',&defaults,&tx)}
               else{parse_jsonl(path,&defaults,&tx)};
    match result{Ok(())=>println!("END:{}",tx.count.get()),Err(e)=>println!("ERR:{e}")}
}
"""
def native(path,mode,source,target,domain,stop="none"):
    entry="stream-delimited" if mode in ("csv","ecdict","tsv","tab") else "stream"
    return [str(C),entry,mode,source,target,domain,str(path),stop]
def compare(oracle,path,mode,source="en",target="zh",domain="test",expected=None,error=None):
    args=[mode,source,target,domain,str(path)]
    r=subprocess.Popen([str(oracle),*args],stdout=subprocess.PIPE,text=True)
    c=subprocess.Popen(native(path,mode,source,target,domain),stdout=subprocess.PIPE,text=True)
    count=0
    try:
        while True:
            a=r.stdout.readline();b=c.stdout.readline()
            assert a and b,(mode,path.stat().st_size,count,a[:100],b[:100])
            if a.startswith(("END:","ERR:")):
                assert a==b,(mode,count,a,b)
                if expected is not None:assert a==f"END:{expected}\n",(count,a)
                if error is not None:assert a==f"ERR:{error}\n",(count,a)
                break
            assert json.loads(a)==json.loads(b),(mode,count,a[:300],b[:300]);count+=1
        assert not r.stdout.read() and not c.stdout.read()
        assert r.wait(timeout=20)==c.wait(timeout=20)==0
    finally:
        for proc in (r,c):
            if proc.poll() is None:proc.kill();proc.wait()
    return count
def output(path,mode,stop="none",source="en",target="zh",domain="test"):
    raw=subprocess.check_output(native(path,mode,source,target,domain,stop),timeout=10,text=True).splitlines()
    return [json.loads(x) for x in raw[:-1]],raw[-1]
def main():
    with tempfile.TemporaryDirectory(prefix="vr-dict-stream-") as tmp:
        p=Path(tmp)
        (p/"src").mkdir();(p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="dictionary-stream-oracle"\nversion="0.0.0"\nedition="2021"\n'
          '[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\ncsv="=1.4.0"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        oracle=p/"target/debug/dictionary-stream-oracle";file=p/"archive.dat"
        cases=rows=0
        def exact(raw,mode,expected=None,error=None,source="en",target="zh",domain="test"):
            nonlocal cases,rows
            file.write_bytes(raw.encode() if isinstance(raw,str) else raw)
            rows+=compare(oracle,file,mode,source,target,domain,expected,error);cases+=1
        for mode in ("cedict","cc-cedict"):
            exact("# comment\r\n電路 电路 [dian4 lu4] /circuit/electricity/\r\n同 同 [p] /A/a/B/\n"
                  "a b [p] /x\u0000y/",""+mode,3,source="zh",target="en")
            exact(b"",mode,0)
            exact(b"a b [p] /good/\n# \xff\n",mode,error="stream did not contain valid UTF-8")
            # Align text and last record across the native 64KiB read boundary.
            exact(("#"+"a"*65527+"\n"+"a b [p] /🦀/\n").encode(),mode,1)
            exact("#"+"x"*(4*1024*1024-2)+"\n",mode,0)
        for mode in ("jsonl","wiktextract"):
            exact(b'\xff\n{"word":"a","translations":[{"word":"x"}]}\r\n{broken\n'
                  b'{"word":"b","translations":[{"word":"y"}]}',mode,2)
            exact(b"",mode,0)
            prefix=b'{"word":"x","translations":[{"word":"y"}],"padding":"'
            suffix=b'"}\n';size=4*1024*1024
            line=prefix+b"x"*(size-len(prefix)-len(suffix))+suffix
            exact(line,mode,1)
            exact(b'{"word":"a","translations":[{"word":"x"}]}\n'+line[:-1]+b" \n",mode,
                  error="dictionary JSONL line exceeds 4 MiB")
            exact(b" "*65535+b'\n{"word":"a","translations":[{"word":"x"}]}\n',mode,1)
        for mode in ("csv","ecdict","tsv","tab"):
            d=b"," if mode in ("csv","ecdict") else b"\t"
            def rec(*fields):
                return d.join(b'"'+f.replace(b'"',b'""')+b'"' for f in fields)
            exact(b"\xef\xbb\xbf"+rec(b"word",b"translation",b"word",b"tags",b"collins")+b"\r\n"+
                  rec(b"old",b"a;A;b",b"new",b"x|x|y",b"1")+b"\n"+rec(b"ragged",b"translated"),mode,2)
            exact(b"\xef\xbb\xbf",mode,0)
            exact(b"\xef\xbb",mode,0)
            exact(b'""'+d+b'x\n',mode,0)
            exact(b'a'+d+b'"x\r\ny"\r\n'+b'b'+d+b'"truncated\nnext'+d+b'z',mode,2)
            exact(b'"a"junk'+d+b'x\r\n'+b'a"b'+d+b'"y"tail"z',mode,2)
            exact(b"\xff"+d+b"\xe1\x80Q\n"+b"\x00"+d+b"\xe2\x82\n",mode,2)
            # Double-quote pair at indices 65535/65536.
            exact(b'"'+b"a"*65534+b'""b"'+d+b"x\n",mode,1)
            # CRLF outside and inside quotes at the refill seam.
            exact(b"a"+d+b"x"*65533+b"\r\n"+b"b"+d+b"y",mode,2)
            exact(b'a'+d+b'"'+b"x"*65532+b'\r\ny"\r\n',mode,1)
            # UTF-8 and invalid UTF-8 maximal prefix straddle chunk boundary.
            exact(b"a"+d+b"x"*65533+"🦀".encode()+b"\n",mode,1)
            exact(b"a"+d+b"x"*65533+b"\xe1\x80Q\n",mode,1)
            exact(b"a"+d+b"x"*(4*1024*1024-3)+b"\n",mode,1)
            # JSON array in a >2MiB quoted field, not fallback split text.
            exact(rec(b"a",b'["x","'+b"y"*(3*1024*1024)+b'"]')+b"\n",mode,1)
            # Lossy UTF8 grows a field beyond raw bytes; still JSON array.
            exact(rec(b"a",b'["x","'+b"\xff"*(1024*1024)+b'"]')+b"\n",mode,1)
        # Real input >2MiB and total rows >16,384: old bounded aggregate
        # rejects these, stream emits every row without retained array.
        count=20000
        with file.open("wb") as out:
            for i in range(count):
                out.write(f"傳{i} 传{i} [p] /{'a'*110}/term{i}/\n".encode())
        assert file.stat().st_size>2*1024*1024
        rows+=compare(oracle,file,"cedict","zh","en","domain",count);cases+=1
        with file.open("wb") as out:
            for i in range(count):
                out.write((json.dumps({"word":f"x{i}","translations":[{"word":"译文"}],"tags":["tag"],"padding":"X"*100},ensure_ascii=False)+"\n").encode())
        assert file.stat().st_size>2*1024*1024
        rows+=compare(oracle,file,"jsonl","en","zh","domain",count);cases+=1
        for mode in ("csv","ecdict","tsv","tab"):
            d=b"," if mode in ("csv","ecdict") else b"\t"
            with file.open("wb") as out:
                out.write(d.join([b"word",b"translation",b"collins"])+b"\r\n")
                for i in range(count):
                    out.write(d.join([f"x{i}".encode(),b'"'+b"t"*105+b'\r\nu"',b"1"])+b"\n")
            assert file.stat().st_size>2*1024*1024
            rows+=compare(oracle,file,mode,"en","zh","domain",count);cases+=1
        # Explicit cancellation and callback refusal preserve emitted prefix
        # and are failures, not a successful partial archive.
        raw=b'{"word":"a","translations":[{"word":"x"}]}\n{"word":"b","translations":[{"word":"y"}]}\n{"word":"c","translations":[{"word":"z"}]}\n'
        file.write_bytes(raw)
        all_rows,terminal=output(file,"jsonl")
        assert terminal=="END:3"
        for stop,expected,term in [("pre_cancel",0,"ERR:dictionary parsing worker interrupted"),
                                   ("cancel:1",1,"ERR:dictionary parsing worker interrupted"),
                                   ("close:1",1,"ERR:dictionary parser receiver closed")]:
            got,end=output(file,"jsonl",stop)
            assert got==all_rows[:expected] and end==term,(stop,got,end)
        got,end=output(file,"jsonl","mutate")
        assert got==all_rows and end=="ERR:dictionary archive changed during parsing",(got,end)
        # C-only safe CEDICT per-line bound, regular fd and original upload
        # size cap, no data allocation/read on a sparse oversized archive.
        file.write_bytes(b"#"+b"x"*(4*1024*1024))
        assert output(file,"cedict")==([],"ERR:dictionary CEDICT line exceeds 4 MiB bounded streaming limit")
        file.write_bytes(b"x,y\n")
        assert output(file,"tmx")==([],"ERR:unsupported dictionary streaming format")
        for mode in ("csv","ecdict","tsv","tab"):
            d=b"," if mode in ("csv","ecdict") else b"\t"
            raw=b"\n".join(x+d+y for x,y in [(b"a",b"x"),(b"b",b"y"),(b"c",b"z")])+b"\n"
            file.write_bytes(raw);all_rows,terminal=output(file,mode)
            assert terminal=="END:3"
            for stop,expected,term in [("pre_cancel",0,"ERR:dictionary parsing worker interrupted"),
                                       ("cancel:1",1,"ERR:dictionary parsing worker interrupted"),
                                       ("close:1",1,"ERR:dictionary parser receiver closed")]:
                got,end=output(file,mode,stop)
                assert got==all_rows[:expected] and end==term,(mode,stop,got,end)
            got,end=output(file,mode,"mutate")
            assert got==all_rows and end=="ERR:dictionary archive changed during parsing",(mode,got,end)
            file.write_bytes(b"a"+d+b"x\n"+b'b'+d+b'"'+b"y"*(4*1024*1024)+b'"\n')
            got,end=output(file,mode)
            assert got==all_rows[:1] and end=="ERR:dictionary delimited record exceeds 4 MiB bounded streaming limit"
            file.write_bytes(b"a"+d+b"x\n"+b"b"+d+b"y"+d+b"x"+(d+b"x")*4094+b"\n")
            got,end=output(file,mode)
            assert got==all_rows[:1] and end=="ERR:dictionary parser exceeds column budget"
        fifo=p/"fifo";os.mkfifo(fifo)
        assert output(fifo,"jsonl")==output(fifo,"csv")==([],"ERR:dictionary stream requires regular archive fd")
        with file.open("wb") as out:out.truncate(512*1024*1024+1)
        assert output(file,"jsonl")==output(file,"csv")==([],"ERR:dictionary upload exceeds 512 MiB")
        with file.open("wb") as out:out.truncate(512*1024*1024)
        assert output(file,"jsonl","pre_cancel")==output(file,"csv","pre_cancel")==([],"ERR:dictionary parsing worker interrupted")
        print(f"PASS {cases} exact extracted Rust/C fd streaming line/delimited archives and {rows} emitted Drafts; late errors, receiver/cancel, fd position/identity, regular file and size guards")
if __name__=="__main__":main()