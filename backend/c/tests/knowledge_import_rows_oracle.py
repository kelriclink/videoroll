#!/usr/bin/env python3
"""Actual extracted Rust parse/CSV/SRT pure oracle; synthetic stdin only."""
import os,subprocess,tempfile,pathlib,json,random
import source_recovery_differential as fixture
CORE=fixture.C.parent/"vr_knowledge_import_rows_test"
SOURCE=(fixture.ROOT/"rust/src/subtitle_knowledge_import_v1.rs").read_text()
def main():
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-rows-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-knowledge-rows-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\ncsv="=1.4.0"\nserde_json="=1.0.154"\n')
        original=SOURCE[SOURCE.index("const MAX_FILE_BYTES"):SOURCE.index("pub async fn import(")]
        (p/"src/main.rs").write_text('''use serde_json::{Value,Map,json};use std::{path::Path,io::Read};
enum AppError{Invalid(String)} type AppResult<T>=Result<T,AppError>;
'''+original+'''
fn main(){let a:Vec<_>=std::env::args().collect();let mut raw=Vec::new();std::io::stdin().read_to_end(&mut raw).unwrap();
match parse(&a[2],&raw,&a[1],&a[3],&a[4]){
Ok((_,rows))=>{println!("200 {}",rows.len());println!("{}",json!(rows));},
Err(AppError::Invalid(s))=>{println!("400 0");println!("invalid input: {}",s);}
}}''')
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target")),check=True,timeout=180)
        rust=p/"target/debug/vr-knowledge-rows-oracle"
        def paired(fmt,raw,filename=None,lang="zh",domain="PCB"):
            args=[fmt,filename or ("a."+fmt),lang,domain]
            a=subprocess.check_output([str(rust),*args],input=raw).decode().split("\n",1)
            b=subprocess.check_output([str(CORE),*args],input=raw).decode().split("\n",1)
            assert a[0]==b[0],(fmt,raw[:100],a[0],b[0],a[1][:150],b[1][:150])
            if a[0].startswith("200"):assert json.loads(a[1])==json.loads(b[1]),(fmt,raw[:200],a[1][:300],b[1][:300])
            else:assert a[1]==b[1],(fmt,raw[:200],a,b)
        csv=[
          b"term,translation,aliases\nGPU,graphics,card|processor\n",
          b"\xef\xbb\xbfterm,translation,aliases\r\nGPU,\"graphics, card\",\" a | b ; a ; ; \"\r\n",
          b"term,term,aliases,aliases, ,DOMAIN\nold,new,a,b|c,ignored, x \n",
          b"Title,Content\nTitle,Content\n",
          b"term,translation\n",
          b"",
          b"\r\n\r\n",
          b"\n\nterm,translation\r\n\r\nA,B\r\n",
          b",,\nA,B,C\n",
          b'""\n"field"\n',
          b"term,translation\none\n",
          b"term,translation\nA,B,C\n",
          b'term,translation,aliases\n"multi\r\nline","quote ""here""","x;y"\n',
          b'term,translation\n"abc"tail,z\n',
          b'term,translation\n"unclosed,value\n',
          b'term,translation\nA,\n',
          b'term,translation\nA\x00B,C\n',
          b'term,translation\nA,\xef\xbb\xbfB\n',
          b'\xef\xbb\xbf\xef\xbb\xbfterm,translation\nA,B\n',
          " term　,translation,aliases\n　中文　, 翻译 , 别名； ; 二| 三 |二\n".encode(),
          b"term,translation\nA,\xff",
          b"term,translation\n"+b"a,b\n"*2000,
          b"term,translation\n"+b"a,b\n"*2001,
        ]
        for raw in csv: paired("csv",raw)
        rng=random.Random(20261223)
        for _ in range(100):
            tokens=[rng.choice([b"a",b",",b'"',b'\r',b'\n',b' ',b';',b'|',b'\x00']) for _ in range(rng.randrange(0,40))]
            raw=b"term,translation,aliases\r\n"+b"".join(tokens)
            paired("csv",raw)
        srt=[
          b"",b"\r\n",b"1\n00:00:00 --> 00:00:01\nhello\n\n2\n00:00:02 --> 00:00:03\nworld\n",
          b"1\r\n00:00:01 --> 00:00:02\r\n hello \r\n line \r\n\r\n2\r0 --> 1\rworld\r",
          b"1\n2\n-->\nbody\n\n --> \nfirst\n",
          "　\n 001 \n 00 --> 01 \n　你好　\n世界\n\ntext".encode(),
          b"\xef\xbb\xbf1\n0-->1\ncue",
          b"0\n0-->1\n"+b"a"*3999+b"\n\nX",
          b"a"*4000+b"\n\n"+b"b"*2,
          b"a"*4001+b"\n\n"+b"b"*4001+b"\n\nlast",
          ("中"*1333+"\n\n尾").encode(),
          b"x\n\n"*50,b"x\n\n"*51,b"x\n\n"*100000,b"x\n\n"*100001,
          b"\xff",b"x"*(5*1024*1024+1)
        ]
        for raw in srt:paired("srt",raw,filename="C:\\folder\\sub.srt",lang="zh-CN",domain="科技")
        for file in ("", "folder/", "folder\\", "路径/片段.srt"):paired("srt",b"abc",filename=file or "folder/")
        print("PASS",len(csv)+100,"CSV and",len(srt)+4,"SRT exact extracted original Rust parse row/error oracle (actual csv crate)",flush=True)
if __name__=="__main__":main()
