#!/usr/bin/env python3
"""Exact extracted Rust per-row preparation and validation oracle; no I/O beyond synthetic stdin."""
import json,os,pathlib,subprocess,tempfile
import source_recovery_differential as fixture
CORE=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_knowledge_import_rows_test"
def main():
    importer=(fixture.ROOT/"rust/src/subtitle_knowledge_import_v1.rs").read_text()
    writer=(fixture.ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
    # Exact source up to the actual create call; serialize the typed value
    # solely for the oracle (derive Serialize in addition to Deserialize).
    original=writer[writer.index("#[derive(Debug, Deserialize)]"):writer.index("pub async fn create(")].replace("Debug, Deserialize","Debug, Deserialize, serde::Serialize")
    row=importer[importer.index("        let mut row = row.as_object()"):importer.index("        let result = match result {")]
    row=row.replace("skipped += 1;\n            continue;","return (204, json!(\"skipped\"));").replace("crate::subtitle_knowledge_write_v1::Upsert","Upsert")
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-prep-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-knowledge-prep-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\n')
        (p/"src/main.rs").write_text('''use serde_json::{Value,json}; use serde::Deserialize;
use std::io::Read;
enum AppError{Invalid(String)} type AppResult<T>=Result<T,AppError>;
'''+original+'''
fn prep(row:Value,lang:&str,domain:&str)->(u16,Value){
'''+row+'''
match result {Ok(payload)=>match validate(&payload){Ok(())=>(200,json!(payload)),Err(AppError::Invalid(s))=>(400,json!(format!("invalid input: {s}")))},Err(_)=>(400,json!("invalid input: knowledge import item schema invalid"))}}
fn main(){let args:Vec<_>=std::env::args().collect();let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();let row:Value=serde_json::from_str(&raw).unwrap();let (code,out)=prep(row,&args[1],&args[2]);println!("{code}");println!("{out}");}
''')
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target")),check=True,timeout=180)
        rust=p/"target/debug/vr-knowledge-prep-oracle"
        rows=[{},{"term":"x"},{"term":"x","translation":"y"},{"term":"　","translation":"t","confidence":"bad"},{"term":"x","translation":"　","status":None},{"item_type":17},{"item_type":17,"term":"a","translation":"b"},{"item_type":"Term"},{"item_type":"document"},{"item_type":"document","title":"t"},{"item_type":"document","content":"c","aliases":"a | b; a ;　"},{"item_type":"document","title":1,"content":"x"},{"item_type":"document","title":"x","confidence":1.01},{"term":"x","translation":"y","confidence":0.1,"sources":[{"x":1}]},{"term":"x","translation":"y","sources":[1]}, {"term":"x","translation":"y","aliases":["a",7]}, {"term":"x","translation":"y","aliases":""},{"term":"x","translation":"y","aliases":None},{"term":"x","translation":"y","target_lang":""},{"term":"x","translation":"y","domain":None},{"term":"x","translation":"y","created_by":"bulk:srt"},{"term":"x","translation":"y","status":" "},{"term":"x\u0000y","translation":"z","sources":[{"\u0000":"z","duplicate":2}]},{"term":"x","translation":"y","ignored":{"unknown":True}}]
        inputs=[json.dumps(x,ensure_ascii=False).encode() for x in rows]
        inputs += [b'{"term":"old","term":"new","translation":"t","aliases":["a"],"aliases":"b|c"}',b'{"term":"x","translation":"t","sources":[{"key":"old","key":"new"}]}']
        # Systematically cover scalar vs array and exact skip precedence.
        for field in ["item_type","target_lang","domain","created_by","aliases","sources","confidence","status","title"]:
            for value in [None,[],{},False,7,"","　","x"]:
                inputs.append(json.dumps(dict(term="x",translation="y",**{field:value}),ensure_ascii=False).encode())
        for raw in inputs:
            a=subprocess.check_output([str(rust)," zh-CN "," PCB "],input=raw).decode().splitlines()
            b=subprocess.check_output([str(CORE),"--prepare"," zh-CN "," PCB "],input=raw).decode().splitlines()
            assert a[0]==b[0],(raw,a,b)
            assert json.loads(a[1])==(json.loads(b[1]) if b[0]=="200" else b[1]),(raw,a,b)
        # Intentional dormant resource bounds (not claimed Rust equivalence).
        for raw,reason in [
            (json.dumps(dict(term="x",translation="y",aliases="a|"*65537)).encode(),"knowledge import aliases exceed bound"),
            (json.dumps(dict(term="x",translation="y",ignored=[0]*262145)).encode(),"knowledge import row exceeds shape bound")]:
            b=subprocess.check_output([str(CORE),"--prepare","zh",""],input=raw).decode().splitlines()
            assert b==["503",reason],b
        print("PASS",len(inputs),"exact extracted original Rust import preparation/skip/schema/semantic cases")
if __name__=="__main__":main()
