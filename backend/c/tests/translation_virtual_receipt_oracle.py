#!/usr/bin/env python3
"""Exact original pure source fragments; completed classified fictional markers."""
import itertools,json,os,re,subprocess,sys,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[3]
MAX=(1<<64)-1
def frag(s,a,b):
    p=s.index(a)
    return s[p:s.index(b,p)]
def oracle():
    usage=(ROOT/"rust/src/ai_usage.rs").read_text()
    test=(ROOT/"rust/src/subtitle_translate_test_v1.rs").read_text()
    error=(ROOT/"rust/src/error.rs").read_text()
    inner=frag(usage,"async fn chat_json_inner(","#[cfg(test)]")
    records=re.findall(r"UsageRecord\s*\{([^}]+)\}",inner)
    assert len(records)==7,len(records)
    # Source order: initial failure, HTTP, declared oversized, stream oversized,
    # read error, parse error, then success. Extract receipt field expressions.
    records=records[-1:]+records[:-1]
    arms=[]
    for i,record in enumerate(records):
        success=re.search(r"success: (true|false),",record)[1]
        status=re.search(r"status: (.*),",record)[1]
        error_type=re.search(r"error_type: (.*),",record)[1]
        usage_field=re.search(r"usage: (.*),",record)[1]
        arms.append(f"{i}=>({success},{status},{error_type},{usage_field}),")
    save=frag(usage,"async fn save(","/// Fetch and parse")
    latency=re.search(r"\.bind\((item\.elapsed\.as_millis\(\)\.min\(i32::MAX as u128\) as i32)\)",save)[1]
    error_message=re.search(r'item\.error_type\s*\.map\(\|_\| "[^"]+"\)',save)[0]
    assert 'Self::Upstream(_) | Self::Unavailable(_) => StatusCode::BAD_GATEWAY' in error
    public=re.search(r'StatusCode::BAD_GATEWAY => ("[^"]+").to_string\(\)',error)[1]
    tail=frag(test,"    let raw = message_text(&envelope)?;","\n}\n\npub fn router")
    assert tail.count('provider == "openai"')==1
    tail=tail.replace('provider == "openai"',"!raw_mode")
    assert tail.count("Ok(Json(json!") == 1
    tail=tail.replace('Ok(Json(json!({"translated_text":translated})))','Ok(json!({"translated_text":translated}))')
    assert 'None,\n        256 * 1024,\n        "translation test",' in test
    return r'''
use serde_json::{json,Value};
use std::io::{self,BufRead};
use http::StatusCode;
enum AppError{Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
''' +frag(usage,"fn counts(","fn estimated_cost(")+frag(test,"fn message_text(","async fn test(")+r'''
fn translate(envelope:Value,raw_mode:bool,source:&str)->AppResult<Value>{
'''+tail+r'''
}
struct Elapsed(u128);
impl Elapsed{fn as_millis(&self)->u128{self.0}}
struct Item<'a>{elapsed:Elapsed,error_type:Option<&'a str>}
fn fixture(c:&Value)->Value{
    let outcome=c[0].as_u64().unwrap();
    let marked=c[1].as_u64().unwrap();
    let status=StatusCode::from_u16(if marked==0{200}else{marked as u16}).unwrap();
    let elapsed=((c[4].as_u64().unwrap() as u128)<<64)|(c[5].as_u64().unwrap() as u128);
    let choices=match c[2].as_u64().unwrap(){
        0=>json!([]),1=>json!([{}]),2=>json!([{"message":{"content":null}}]),
        3=>json!([{"message":{"content":" \t\u{3000}"}}]),
        4=>json!([{"message":{"content":" fixture-output "}}]),
        5=>json!([{"message":{"content":r#"{"translation":" fixture-output "}"#}}]),
        6=>json!([{"message":{"content":"{}"}}]),
        7=>json!([{"message":{"content":r#"{"translation":false}"#}}]),
        8=>json!([{"message":{"content":r#"{"translation":"　"}"#}}]),
        9=>json!([{"message":{"content":r#"{"translation":"first","translation":"last"}"#}}]),
        10=>json!([{"message":{"content":"[1]"}}]),
        11=>json!([{"message":{"content":"null"}}]),
        12=>json!([{"message":{"content":42}}]),
        13=>json!([{"message":{"content":" \u{a0}fixture-output\u{3000} "}}]),
        _=>unreachable!()
    };
    let usage=match c[3].as_u64().unwrap(){
        0=>Value::Null,1=>json!({}),
        2=>json!({"prompt_tokens":2,"completion_tokens":3}),
        3=>json!({"prompt_tokens":0,"input_tokens":8,"completion_tokens":-1,"output_tokens":9}),
        4=>json!({"prompt_tokens":1.0,"input_tokens":8,"completion_tokens":"2","output_tokens":9}),
        5=>json!({"prompt_tokens":2147483648u64,"completion_tokens":2147483647}),
        6=>json!({"prompt_tokens":9223372036854775808u64,"input_tokens":3,"completion_tokens":2,"total_tokens":1}),
        7=>json!({"prompt_tokens":i64::MIN,"completion_tokens":i64::MAX,"total_tokens":-1}),
        8=>json!({"prompt_tokens":2,"completion_tokens":3,"total_tokens":10}),
        9=>serde_json::from_str(r#"{"prompt_tokens":1,"prompt_tokens":9,"total_tokens":0}"#).unwrap(),
        10=>json!([]),_=>unreachable!()
    };
    let envelope=json!({"choices":choices,"usage":usage});
    let (success,record_status,error_type,usage)=match outcome{
'''+''.join(arms)+r'''
        _=>unreachable!()
    };
    let (input,output,total)=counts(usage);
    let item=Item{elapsed:Elapsed(elapsed),error_type};
    let receipt=json!({"success":success,"status":record_status.map(i32::from),
        "input":input,"output":output,"total":total,"task_id":null,
        "latency":'''+latency+r''',"error_type":item.error_type,"error_message":'''+error_message+r'''});
    let body=if success{translate(envelope,c[6].as_bool().unwrap(),"fixture-source").ok()}else{None};
    let (public_status,body)=match body{Some(v)=>(200,v),None=>(502,json!({"detail":'''+public+r'''}))};
    // Virtual persistence result is irrelevant, matching original save().
    json!({"attempts":1,"receipt":receipt,"status":public_status,"body":body})
}
fn main(){for line in io::stdin().lock().lines(){println!("{}",fixture(&serde_json::from_str(&line.unwrap()).unwrap()));}}
'''
def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    output=subprocess.check_output([str(binary)],input=data,timeout=120).decode().splitlines()
    assert len(output)==len(cases),(len(output),len(cases))
    return output
def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    elapsed=[(0,0),(0,2147483647),(0,2147483648),(0,MAX),(1,0),(MAX,MAX)]
    cases=[[0,status,c,u,h,l,mode,saved]
           for status,c,u,(h,l),mode,saved in itertools.product((200,299),range(14),range(11),elapsed,(False,True),(False,True))]
    cases += [[o,status,c,u,h,l,mode,saved] for o in range(1,7)
              for status in ((0,) if o==1 else (100,199,300,400,429,599,999) if o==2 else (200,299))
              for c,u,(h,l),mode,saved in itertools.product((0,5),(0,5),elapsed,(False,True),(False,True))]
    holds=[[7,200,0,0,0,0,False,True],[0,300,0,0,0,0,False,True],
           [1,200,0,0,0,0,False,True],[2,200,0,0,0,0,False,True],
           [3,400,0,0,0,0,False,True],[0,200,14,0,0,0,False,True],
           [0,200,0,11,0,0,False,True],[0,99,0,0,0,0,False,True],
           [0,1000,0,0,0,0,False,True]]
    with tempfile.TemporaryDirectory(prefix="vr-translation-virtual-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle";src.write_text(oracle())
        failures=[]
        for serde,http in itertools.product(sorted(deps.glob("libserde_json-*.rlib")),sorted(deps.glob("libhttp-*.rlib"))):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                "--extern",f"serde_json={serde}","--extern",f"http={http}","-o",str(rust)],capture_output=True,timeout=60)
            if p.returncode==0:break
            failures.append(p.stderr.decode(errors="replace")[-2000:])
        else:raise RuntimeError("source oracle unavailable "+repr(failures))
        counts=[0,0,0]
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            counts[0]+=1
            if actual["status"]==200:counts[1]+=1
            elif actual["receipt"]["success"]:counts[2]+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {counts[0]} exact virtual attempt/DTO receipts ({counts[1]} public success, {counts[2]} success telemetry with public502), {len(holds)} holds; no actual operations")
if __name__=="__main__":main()
