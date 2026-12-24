#!/usr/bin/env python3
"""Offline synthetic wiki response decoding against original Rust source."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_wiki_response_driver"
A=(ROOT/"rust/src/agent_tools.rs").read_text()
WIKI=A[A.index("fn wiki_pages("):A.index("impl RetrievalQuery {",A.index("fn wiki_pages("))]
RUST=r'''
use serde_json::{Value,json};
use std::{collections::HashSet,io::{self,BufRead}};
enum AppError{Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
struct WebEvidence{title:String,url:String,snippet:String}
'''+WIKI+r'''
fn main(){
 for line in io::stdin().lock().lines(){
  let row:Value=serde_json::from_str(&line.unwrap()).unwrap();
  let v=match wiki_pages(&row){
   Ok(rows)=>json!(rows.iter().map(|r|json!({"title":r.title,"url":r.url,"snippet":r.snippet})).collect::<Vec<_>>()),
   Err(AppError::Unavailable(e))=>json!({"error":e})
  };
  println!("{}",v);
 }
}
'''
MAX=2**64-1
def page(pageid=1,ns=0,index=0,title="toy title",extract="toy extract",**kw):
    return dict(pageid=pageid,ns=ns,index=index,title=title,extract=extract,**kw)
def case(rows):
    return {"query":{"pages":rows}}
def cases():
    yield {}
    yield {"error":None,"query":{"pages":[]}}
    yield {"error":False,"batchcomplete":True}
    yield {"batchcomplete":True}
    yield {"batchcomplete":1}
    yield {"batchcomplete":True,"query":None}
    yield {"query":{"pages":None}}
    yield {"query":[{"pages":[]}]}
    yield case([])
    yield case([page(44,index=2,title="B",extract="B text"),
        page(11,index=1,title="A",extract="A  text",fullurl="https://example.invalid"),
        page(11,index=3,title="duplicate"),page(12,ns=1),page(13,missing=True)])
    yield case([page(3,index=1,title="3"),page(2,index=1,title="2"),page(2,index=1,title="tie later"),
        page(4,index=0,title="4"),page(1,index=2,title="1")])
    yield case([page(1,missing=None),page(2,invalid=False),page(3,ns=0.0),page(4,ns="0"),page(5,ns=False),
        page(0),page(-1),page(1.0),page("1"),page(MAX),page(2**63),page(1)])
    yield case([page(1,index=-1),page(2,index=1.0),page(3,index=MAX),page(4,index=0),page(5,index=None)])
    yield case([page(title=" \u00a0"+"🧪"*200+"z\u3000 ",extract=" \u0085A\t B\u2028中文\n\x00Z "),page(2,title="\u3000",extract="x")])
    yield case([page(extract="x"*1199+" "+"Y"),page(2,extract="🧪"*1201),page(3,extract=" "*500+"abc"+" "*300)])
    yield case([page(title="x",extract="  "),page(2,title=None),page(3,extract=17),None,3,[],{},page(4)])
    yield case([None]*19+[page(9),page(10,index=0)])
    yield case([None]*20+[page(10)])
    yield case([page(i,index=MAX,title=str(i)) for i in range(20,0,-1)])
    rng=random.Random(20261225)
    texts=["toy"," \n alpha\u3000beta ", "中 文","🧪"*200,"","\x00x",None,7,"x"*201,"x"*1199+" "+"Y"]
    for _ in range(200):
        rows=[]
        for _ in range(rng.randrange(0,28)):
            if rng.randrange(8)==0:rows.append(rng.choice([None,[],{},1,"x"]));continue
            row=page(rng.choice([0,1,2,3,4,5,MAX,2**63,-1,1.0,"1"]),
                rng.choice([0,0,0,1,-1,None,0.0,"0"]),rng.choice([0,1,2,3,None,MAX,0.0,-1]),
                rng.choice(texts),rng.choice(texts))
            if rng.randrange(10)==0:row["missing"]=rng.choice([None,False,True])
            if rng.randrange(10)==0:row["invalid"]=rng.choice([None,False,True])
            rows.append(row)
        yield case(rows)
def run(binary,fixtures):
    raw="".join(json.dumps(x,ensure_ascii=False)+"\n" for x in fixtures).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw).splitlines()]
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-wiki-response-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            f"--extern=serde_json={lib}","-o",str(binary)],check=True)
        want,got=run(binary,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,a,b)
        assert got[1]=={"error":"Wikipedia API returned an error"}
        assert got[3]==[] and got[5]=={"error":"invalid Wikipedia page response"}
        assert got[9][0]["url"]=="https://en.wikipedia.org/?curid=11" and got[9][0]["snippet"]=="A text"
        assert [r["title"] for r in got[10]]==["4","2","3"] and len(got[13][0]["title"])==200
        assert got[14][0]["snippet"].endswith(" ") and len(got[14][0]["snippet"])==1200
        assert got[17]==[]
    held=[{str(i):i for i in range(257)},case([page(title="x"*(1024*1024+1))]),
          case([page(extract="x"*(1024*1024+1))]),case([{str(i):i for i in range(257)}])]
    assert run(C,held)==[{"held":True}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C synthetic wiki response vectors +4 conservative holds; no network/model/DB")
if __name__=="__main__":
    main()
