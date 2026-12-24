#!/usr/bin/env python3
"""Source-extracted receipt DTOs and virtual decode order, not scheduler state."""
import itertools,json,os,re,subprocess,sys,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[3]
def frag(s,a,b):
    i=s.index(a)
    return s[i:s.index(b,i)]
def source():
    create=(ROOT/"rust/src/subtitle_jobs_create_v1.rs").read_text()
    selective=(ROOT/"rust/src/subtitle_retranslate_v1.rs").read_text()
    manual=(ROOT/"rust/src/task_manual.rs").read_text()
    error=(ROOT/"rust/src/error.rs").read_text()
    normal_tail=frag(create,'    .ok_or_else(|| AppError::Unavailable("native subtitle stage not durably queued"','\n}\npub fn router')
    selective_tail=frag(selective,'    .ok_or_else(|| AppError::Unavailable("selective subtitle stage not queued"','\n}\npub fn router')
    manual_tail=frag(manual,'    .ok_or_else(|| AppError::Unavailable("new V2 workflow has no stage job"','\n}\nasync fn manual_subtitle')
    legacy=frag(create,'    if let Some(row) = existing {','\n    let actual:')
    assert "status::text IN ('queued','running')" in create
    dto=frag(manual,"struct ManualJobResponse {","\nasync fn response")
    def public_text(name):
        return re.search(r"StatusCode::"+name+r' => ("[^"]+").to_string\(\)',error)[1]
    prefix=re.search(r'#\[error\("([^"]+)"\)\]\s*Conflict\(String\)',error)[1]
    assert prefix=="conflict: {0}"
    assert "Self::Conflict(_) => StatusCode::CONFLICT" in error
    assert "Self::Upstream(_) | Self::Unavailable(_) => StatusCode::BAD_GATEWAY" in error
    assert "Self::Database(_) | Self::Io(_) | Self::Migration(_) =>" in error
    return r'''
use serde_json::{Value,json};
use std::cell::RefCell;
use std::io::{self,BufRead};
struct Json<T>(T);
type Uuid=String;
enum AppError{Unavailable(String),Conflict(String),Database,Hold}
type AppResult<T>=Result<T,AppError>;
const STATES:[&str;11]=["pending","awaiting","running","succeeded","failed","unknown","canceled","paused","","fixture-other","queued"];
struct Row<'a>{state:&'static str,id_ok:bool,state_ok:bool,reads:&'a RefCell<Vec<&'static str>>}
impl Row<'_>{
 fn try_get<T:From<String>,K:AsRef<str>>(&self,k:K)->AppResult<T>{
    if k.as_ref()=="id"{
      self.reads.borrow_mut().push("id");
      if self.id_ok{Ok("00000000-0000-4000-8000-000000000001".to_owned().into())}else{Err(AppError::Database)}
    }else{
      assert!(matches!(k.as_ref(),"status"|"state"));
      self.reads.borrow_mut().push("state");
      if self.state_ok{Ok(self.state.to_owned().into())}else{Err(AppError::Database)}
    }
 }
}
fn normal(row:Option<Row<'_>>)->AppResult<Json<Value>>{
 let row=row
'''+normal_tail+r'''
}
fn selective(row:Option<Row<'_>>)->AppResult<Value>{
 let row=row
'''+selective_tail+r'''
}
'''+dto+r'''
fn manual(job:Option<Row<'_>>)->AppResult<Json<ManualJobResponse>>{
 let job=job
'''+manual_tail+r'''
}
fn legacy(existing:Option<Row<'_>>)->AppResult<Json<Value>>{
'''+legacy+r'''
 Err(AppError::Hold)
}
fn fixture(v:&Value)->Option<Value>{
 let m=v[0].as_u64().unwrap() as usize;
 let s=v[1].as_u64().unwrap() as usize;
 let present=v[2].as_bool().unwrap();
 let id_ok=v[3].as_bool().unwrap();
 let state_ok=v[4].as_bool().unwrap();
 if m>3||s>=STATES.len()||m==3&&(!present||(state_ok&&s!=2&&s!=10)){return None;}
 let reads=RefCell::new(Vec::new());
 let row=present.then_some(Row{state:STATES[s],id_ok,state_ok,reads:&reads});
 let result=match m{
    0=>normal(row).map(|v|v.0),
    1=>selective(row),
    2=>manual(row).map(|v|json!({"job_id":v.0.job_id,"status":v.0.status})),
    3=>legacy(row).map(|v|v.0),
    _=>unreachable!()
 };
 let (status,diagnostic,body)=match result{
    Ok(v)=>(200,None,v),
    Err(AppError::Conflict(s))=>(409,Some(s.clone()),json!({"detail":format!("'''+prefix+r'''",s)})),
    Err(AppError::Unavailable(s))=>(502,Some(s),json!({"detail":'''+public_text("BAD_GATEWAY")+r'''})),
    Err(AppError::Database)=>(500,Some("fixture decode".to_owned()),json!({"detail":'''+public_text("INTERNAL_SERVER_ERROR")+r'''})),
    Err(AppError::Hold)=>return None
 };
 Some(json!({"status":status,"diagnostic":diagnostic,"reads":reads.into_inner(),"body":body}))
}
fn main(){for l in io::stdin().lock().lines(){
 let line=l.unwrap();let v:Value=serde_json::from_str(&line).unwrap();
 match fixture(&v){Some(v)=>println!("{}",v),None=>println!("HOLD")}
}}
'''
def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines
def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    cases=[list(c) for c in itertools.product(range(4),range(11),(False,True),(False,True),(False,True))]
    holds=[[4,0,True,True,True],[0,11,True,True,True],[3,11,True,True,False]]
    with tempfile.TemporaryDirectory(prefix="vr-subtitle-receipt-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle";src.write_text(source())
        errors=[]
        for serde in sorted(deps.glob("libserde_json-*.rlib")):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
              "--extern",f"serde_json={serde}","-o",str(rust)],capture_output=True,timeout=60)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-2000:])
        else:raise RuntimeError("source oracle unavailable "+repr(errors))
        exact=held=0
        status_counts={}
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            if a=="HOLD":
                assert b==a,(case,a,b);held+=1;continue
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            exact+=1
            status_counts[actual["status"]]=status_counts.get(actual["status"],0)+1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {exact} exact virtual subtitle receipt projections {status_counts}, {held} legacy fallthrough/filter holds, {len(holds)} envelope holds")
if __name__=="__main__":main()
