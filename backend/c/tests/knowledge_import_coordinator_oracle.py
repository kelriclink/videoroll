#!/usr/bin/env python3
"""Extract original Rust import loop and use a synthetic, ordered create result.
No DB/model, no real credentials. Test-only C coordinator, not HTTP parity.
"""
import json,os,pathlib,subprocess,tempfile,random
import source_recovery_differential as fixture
CORE=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_knowledge_import_coordinator_test"
ID="00112233-4455-6677-8899-aabbccddeeff"
def main():
    importer=(fixture.ROOT/"rust/src/subtitle_knowledge_import_v1.rs").read_text()
    writer=(fixture.ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
    types=writer[writer.index("#[derive(Debug, Deserialize)]"):writer.index("pub async fn create(")].replace("Debug, Deserialize","Debug, Deserialize, serde::Serialize")
    original=importer[importer.index("    let parsed = rows.len();"):importer.index("\npub fn router()")]
    original=original.replace("crate::subtitle_knowledge_write_v1::Upsert","Upsert")
    original=original.replace("crate::subtitle_knowledge_write_v1::create(State(state.clone()), Json(payload))\n                    .await\n                    .map(|Json(v)| v)","mock(payload, &outcomes, &mut calls)")
    original=original.replace("    Ok(Json(\n        json!({","    Ok(json!({\"code\":200,\"calls\":calls,\"result\": {").replace('"skipped":skipped,"ids":ids,"errors":errors}),\n    ))','"skipped":skipped,"ids":ids,"errors":errors}}))')
    assert ".await" not in original and "Ok(json!" in original
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-coord-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-knowledge-coord-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\nuuid={version="=1.29.3",features=["serde"]}\n')
        (p/"src/main.rs").write_text('''use serde_json::{Value,json};use serde::Deserialize;use uuid::Uuid;use std::{io::Read,fmt};
enum AppError{Invalid(String),Mock(String)} type AppResult<T>=Result<T,AppError>;
impl fmt::Display for AppError{fn fmt(&self,f:&mut fmt::Formatter<'_>)->fmt::Result{match self{AppError::Invalid(s)=>write!(f,"invalid input: {s}"),AppError::Mock(s)=>write!(f,"{s}")}}}
fn invalid(s:&str)->AppError{AppError::Invalid(s.into())}
'''+types+'''
fn mock(payload:Upsert,outcomes:&Value,calls:&mut Vec<Value>)->AppResult<Value>{
 validate(&payload)?;
 let i=calls.len();calls.push(json!(payload));
 let out=outcomes.get(i).cloned().unwrap_or(Value::Null);
 if let Some(error)=out.get("error").and_then(Value::as_str){Err(AppError::Mock(error.into()))}else{Ok(out)}
}
fn run(rows:Vec<Value>,format:&str,lang:&str,domain:&str,outcomes:Value)->AppResult<Value>{
 let mut calls=Vec::new();
'''+original+'''
fn main(){let a:Vec<_>=std::env::args().collect();let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();let v:Value=serde_json::from_str(&raw).unwrap();
 let rows=v["rows"].as_array().unwrap().iter().filter(|r|r.is_object()).cloned().collect::<Vec<_>>();
 match run(rows,&a[1],&a[2],&a[3],v["outcomes"].clone()){Ok(out)=>println!("{out}"),Err(e)=>panic!("{e}")}}
''')
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target")),check=True,timeout=180)
        rust=p/"target/debug/vr-knowledge-coord-oracle"
        def c(v,fmt="json"):
            raw=json.dumps(v,ensure_ascii=False).encode()
            return json.loads(subprocess.check_output([str(CORE),fmt," zh "," PCB "],input=raw))
        def paired(rows,outcomes,fmt="json"):
            v=dict(rows=rows,outcomes=outcomes);raw=json.dumps(v,ensure_ascii=False).encode()
            a=json.loads(subprocess.check_output([str(rust),fmt," zh "," PCB "],input=raw))
            b=c(v,fmt);assert a==b,(str(v)[:300],str(a)[:600],str(b)[:600])
            return b
        ready={"term":"x","translation":"y"}
        cases=[
            ([],[],"json"),([0,None,[],"x"],[],"json"),
            ([{},ready,1,{"item_type":"document","title":"doc"},ready,{"term":"x","translation":""},{"item_type":"weird"},{"term":"x","translation":"y","aliases":False}],
              [{"id":ID},{"error":"stage is not available: OpenAI embedding API key is not set"},{"id":ID}],"json"),
            ([dict(ready,aliases=" x | y; x"),dict(ready,sources=[{"x":1}]),dict(ready,confidence=.1)],
              [{"id":ID.upper()},{"id":ID.replace("-","")},{"id":"{"+ID+"}"}],"csv"),
            ([{"item_type":"document","title":"part 1","content":"a","created_by":"bulk:srt"}],
              [{"error":"stage is not available: OpenAI embedding API key is not set"}],"srt"),
            ([ready]*12,[{}, {"id":7},{"id":"bad"},{"id":None},{"id":"urn:uuid:"+ID},{"id":"URN:UUID:"+ID},{"id":ID.upper()},{"id":"{"+ID.replace("-","")+"}"},{"id":"0"*32},{"id":"f"*32},{"error":"x"},{"error":""}],"json"),
            ([ready]*4,[{"error":"甲😀a"*500},{"error":"😀"*1000+"末尾"},{"error":"é"*1001},{"error":"x\u0000y"}],"json"),
            ([ready]*2000,[{"id":ID}]*2000,"json"),
            ([{"item_type":"invalid"}]*51+[ready,{},ready],[{"id":ID},{"error":"last"}],"json"),
            ([ready]*53,[{"error":"E"+str(i)} for i in range(53)],"json"),
        ]
        for rows,outcomes,fmt in cases:paired(rows,outcomes,fmt)
        rng=random.Random(20261223)
        variants=[ready,{"item_type":"document","content":"z"},{"item_type":"bad"},{"term":"x"},{"term":"x","translation":"t","confidence":2},{"term":"x","translation":"t","aliases":None},{"term":"x","translation":"t","sources":[0]},None,False]
        outcomes=[{"id":ID},{"id":"bad"},{"error":"failure"},{"error":"😀"*1050},{}]
        for _ in range(48):
            paired([rng.choice(variants) for _ in range(rng.randrange(100))],[rng.choice(outcomes) for _ in range(100)])
        # C-only safety boundaries, not claimed as Rust status parity.
        for v,code,calls in [
           (dict(rows=[ready]*2001,outcomes=[]),400,0),
           (dict(rows=[ready]*3,outcomes=[{"id":ID}]*3,stop_after=0),503,0),
           (dict(rows=[ready]*3,outcomes=[{"id":ID}]*3,stop_after=1),503,1),
           (dict(rows=[ready]*3,outcomes=[{"id":ID},{"abort":True},{"id":ID}]),503,2)]:
            b=c(v);assert b["code"]==code and len(b["calls"])==calls and isinstance(b["result"],str),b
        print("PASS",len(cases)+48,"exact extracted Rust import coordinator cases; 4 C admission/cancel/uncertain outcome guards")
if __name__=="__main__":main()
