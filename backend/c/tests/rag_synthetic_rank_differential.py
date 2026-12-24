#!/usr/bin/env python3
"""Fixed synthetic vectors/lexical scores vs original Rust post-fetch ranking."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_rag_synthetic_rank_fixture"
SRC=(ROOT/"rust/src/rag.rs").read_text()
VALIDATE=SRC[SRC.index("fn validate_vec("):SRC.index("fn check_submission(")]
VECTOR=SRC[SRC.index("fn cosine("):SRC.index("pub async fn search(")]
SCORE=SRC[SRC.index("let matching_emb = item"):SRC.index("scores.push(SearchHit {")]
SORT=SRC[SRC.index("scores.sort_by(|a, b| b.score.total_cmp(&a.score));"):SRC.index("Ok(scores)")]
assert "const MAX_RESULTS: usize = 20;" in SRC and "const MAX_EMBED_DIMENSIONS: usize = 4096;" in SRC
RUST=r'''
use serde_json::{Value,json};
use std::io::{self,BufRead};
const MAX_RESULTS:usize=20;
const MAX_EMBED_DIMENSIONS:usize=4096;
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
'''+VALIDATE+VECTOR+r'''
struct Query{embedding:Option<Vec<f32>>,embedding_model:Option<String>,limit:Option<usize>}
struct Item{embedding:Option<Value>,embedding_model:Option<String>,kind:String,confidence:f32}
struct Hit{index:usize,score:f64}
fn opt(v:&Value,key:&str)->Option<String>{v[key].as_str().map(str::to_owned)}
fn rank(v:&Value)->Value{
    let q=&v["query"];
    let query=Query{embedding:serde_json::from_value(q["vector"].clone()).unwrap(),
        embedding_model:opt(q,"model"),limit:q["limit"].as_u64().map(|v|v as usize)};
    let vector=query.embedding.as_ref();
    if let Some(v)=vector{
        if let Err(AppError::Invalid(error))=validate_vec(v){
            return json!({"status":if error=="embedding cannot be a zero vector"{"zero_vector"}else{"invalid_vector"}});
        }
    }
    let mut scores=Vec::new();
    for (index,row) in v["rows"].as_array().unwrap().iter().enumerate(){
        let item=Item{embedding:if row["vector"].is_null(){None}else{Some(row["vector"].clone())},
            embedding_model:opt(row,"model"),kind:row["kind"].as_str().unwrap().into(),
            confidence:serde_json::from_value(row["confidence"].clone()).unwrap()};
        let mut score=row["lexical"].as_f64().unwrap();
        '''+SCORE+r'''
        scores.push(Hit{index,score});
    }
    '''+SORT+r'''
    json!({"status":"ok","hits":scores.iter().map(|h|json!({"index":h.index,"score":h.score})).collect::<Vec<_>>()})
}
fn main(){
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    println!("{}",rank(&v));
 }
}
'''


def row(lexical=0.0,confidence=1.0,kind="passage",vector=None,model=None):
    return {"lexical":lexical,"confidence":confidence,"kind":kind,"vector":vector,"model":model}


def case(rows,vector=None,model=None,limit=None):
    return {"query":{"vector":vector,"model":model,"limit":limit},"rows":rows}


def cases():
    x=[1.0]+[0.0]*15
    y=[0.0,1.0]+[0.0]*14
    z=[-1.0]+[0.0]*15
    yield case([])
    yield case([row(0.039999999),row(0.04),row(0,kind="term",confidence=0.5),row(0.99,confidence=0)])
    yield case([row(0.75),row(0.51,kind="term"),row(0.75),row(0.75)])
    yield case([row(0.75)]*30)
    yield case([row(0.75)]*30,limit=0)
    yield case([row(0.75)]*30,limit=100)
    yield case([row(0.0,kind="term"),row(1.0,kind="term",confidence=0.5),row(1.0)])
    yield case([row(0,vector=x,model="fixed"),row(0,vector=y,model="fixed"),
                row(0.3,vector=z,model="fixed"),row(0.2,vector=x,model="other"),
                row(0.2,vector=x)],x,"fixed")
    yield case([row(0.1,vector=x),row(0.1,vector=x,model=""),row(0.1,vector=x,model="fixed")],x)
    yield case([row(0.1,vector=x),row(0.1,vector=x,model=""),row(0.1,vector=x,model="fixed")],x,"")
    yield case([row(0.1,vector=x,model="a\0b"),row(0.1,vector=x,model="a")],x,"a\0b")
    yield case([row(0.2,vector=[0]*16),row(0.2,vector=[1e-11]*16),row(0.2,vector=[1e-9]*16),
                row(0.2,vector=[1000.00001]+[0]*15),row(0.2,vector=[1000.0]+[0]*15)],x)
    yield case([row(0.2,vector=x[:-1]),row(0.2,vector=x+[0]),row(0.2,vector=[0]*4097),
                row(0.2,vector=[False]+x[1:]),row(0.2,vector=["1"]+x[1:]),
                row(0.2,vector={}),row(0.2,vector=[None]+x[1:])],x)
    yield case([row(0.3,vector=x)],[])
    yield case([row(0.3,vector=x)],x[:-1])
    yield case([row(0.3,vector=x)],[0]*4097)
    yield case([row(0.3,vector=x)],[0]*16)
    yield case([row(0.3,vector=x)],[-0.0]*16)
    yield case([row(0.3,vector=x)],[2**-23]*16)
    yield case([row(0.3,vector=x)],[2**-22]+[0]*15)
    yield case([row(0.3,vector=x)],[1001.0]+[0]*15)
    yield case([row(0.3,vector=x)],[1000.00001]+[0]*15)
    yield case([row(0.3,vector=x)],[-1000.0]+[0]*15)
    q=x+[0.0]*(4096-16)
    yield case([row(0.0,vector=q),row(0.3,vector=[-v for v in q]),row(0.2,vector=x)],q)
    rng=random.Random(46260)
    for _ in range(150):
        def vec(dim):return [rng.choice((-3,-1,-0.5,0.0,0.5,1,3)) for _ in range(dim)]
        dimension=rng.choice((16,17,24))
        q=vec(dimension)
        if all(v==0 for v in q):q[0]=1
        model=rng.choice((None,"fixed",""))
        rows=[]
        for _ in range(rng.randrange(0,24)):
            vector=rng.choice((None,vec(dimension),vec(16),vec(dimension+1)))
            rows.append(row(rng.choice((0.0,0.03,0.04,0.125,0.25,0.5,0.75,1.0)),
                rng.choice((0.0,0.1,0.25,0.5,0.9,1.0)),rng.choice(("term","passage","document")),
                vector,rng.choice((None,"fixed","",model))))
        yield case(rows,q,model,rng.choice((None,0,1,2,8,20,100)))


def run(binary,fixtures):
    raw=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in fixtures)).encode()
    return [json.loads(line) for line in subprocess.check_output([str(binary)],input=raw).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-rag-rank-oracle-") as tmp:
        src=Path(tmp)/"main.rs";rust=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={lib.parent}",
                        f"--extern=serde_json={lib}","-o",str(rust)],check=True)
        want,got=run(rust,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,a,b)
        assert [h["index"] for h in got[1]["hits"]]==[1,2]
        assert [h["index"] for h in got[3]["hits"]]==list(range(8))
        assert got[17]["status"]=="zero_vector"
        assert got[20]["status"]=="invalid_vector" and got[21]["status"]=="ok"
    # Unqualified data are held, not fabricated ranking. Invalid query
    # vector dominates a later unqualified row, just as original validation.
    held=[case([row(-0.1)]),case([row(0.1,confidence=1.1)]),case([row(0.1)]*1501),
          case([row(0.1,model="x"*4097)]),case([row(0.1)],model="x"*4097)]
    assert run(C,held)==[{"status":"held"}]*len(held)
    assert run(C,[case([row(-1)],vector=[0]*16)])==[{"status":"zero_vector"}]
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C fixed-vector rank cases +5 conservative holds; no embedding generation/retrieval/model/DB")


if __name__=="__main__":
    main()
