#!/usr/bin/env python3
"""Read-only native terminal receipt safety, exact Rust pure/source SQL oracle.

Private PG and synthetic canaries; never invokes native GC, terminal cleanup,
receipt retirement UPDATE, file reads, deletion, actual remote worker or model.
"""
import os,json,re,tempfile,pathlib,subprocess,sys
from uuid import uuid4
import source_recovery_differential as f
import worker_report_uuid_differential as seed
CORE=f.C.parent/"vr_terminal_native_core_test"
STORAGE=(f.ROOT/"rust/src/storage.rs").read_text()
TERMINAL=(f.ROOT/"rust/src/maintenance_terminal_storage_v1.rs").read_text()
RENDER=(f.ROOT/"rust/src/render_events.rs").read_text()
REMOTE=(f.ROOT/"rust/src/remote_render/service.rs").read_text()

def build_oracle(root):
    p=root/"oracle";p.mkdir();(p/"src").mkdir()
    (p/"Cargo.toml").write_text('[package]\nname="vr-native-terminal-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nuuid={version="=1.29.3",features=["serde"]}\nserde_json="=1.0.154"\n')
    key=STORAGE[STORAGE.index("pub(crate) fn native_key_task("):STORAGE.index("\n///",STORAGE.index("pub(crate) fn native_key_task("))]
    checked=STORAGE[STORAGE.index("    pub fn checked_key("):STORAGE.index("    /// Verify all existing ancestors")]
    output=REMOTE[REMOTE.index("pub(crate) fn output_kind("):REMOTE.index("pub fn validate_lease(")]
    receipt=REMOTE[REMOTE.index("pub fn receipt("):REMOTE.index("#[cfg(test)]")]
    output=output.replace("crate::media::dubbing_handoff::MODE",'"dub_burn_in"')
    (p/"src/main.rs").write_text('''use uuid::Uuid;use serde_json::json;use std::path::{Path,Component};
struct AppError;impl AppError { #[allow(non_snake_case)] fn Invalid(_:String)->Self{Self} }
type AppResult<T>=Result<T,AppError>;struct AssetRegistry;
impl AssetRegistry {'''+checked+'}\n'+key+output+receipt+'''
fn main(){let a:Vec<_>=std::env::args().collect();
if a[1]=="key"{println!("{}",AssetRegistry::checked_key(&a[2]).ok().and_then(native_key_task).map(|id|id.to_string()).unwrap_or("-".into()));return;}
let task=Uuid::parse_str(&a[2]).unwrap();let exec=Uuid::parse_str(&a[3]).unwrap();let asset=Uuid::parse_str(&a[4]).unwrap();let mode=&a[5];let key=&a[6];
println!("{}",json!({"key_ok":matches_output_key(task,exec,mode,key),"kind":output_kind(mode),"stage":output_stage(mode),"receipt":receipt(exec,Some(asset),Some(key),mode)}));}
''')
    subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target")),check=True,timeout=180)
    return p/"target/debug/vr-native-terminal-oracle"
def pure(binary):
    u="01234567-1234-5678-9abc-123456789abc"
    keys=[f"v2/{kind}/{u}/f" for kind in ("raw","sub","render","dubbing","artifacts","youtube-meta","subtitles","other")]
    keys += [f"v2/raw/{owner}/x" for owner in (u.upper(),u.replace("-",""),"{"+u+"}","urn:uuid:"+u,"URN:UUID:"+u,"bad")]
    keys += [f"v2/raw/{u}",f"v2/raw/{u}/../x",f"v2/raw/{u}/a//b",f"raw/{u}/x",f"v2/raw/{u}/a\\b",f"v2/raw/{u}/文件","/v2/raw/x/y",""]
    for k in keys:
        a=subprocess.check_output([str(binary),"key",k],text=True).strip()
        b=subprocess.check_output([str(CORE),"key",k],text=True).strip()
        assert a==b,(k,a,b)
    print("PASS",len(keys),"actual extracted native_key_task/checked_key cases",flush=True)
def postgres(binary,temp):
    db=f.initialize()
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
    allowed=re.search(r'let allowed:bool=sqlx::query_scalar\(r#"(.*?)"#\)',TERMINAL,re.S).group(1)
    settled=re.search(r'let settled:bool=sqlx::query_scalar\("(.*?)"\)',RENDER,re.S).group(1)
    def q(sql,params):
        for i in range(len(params),0,-1):sql=sql.replace("$"+str(i),params[i-1])
        return f.sql(sql)=="t"
    def snapshot():
        return f.sql("""SELECT md5(jsonb_build_array(
          (SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM render_executions e),
          (SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j),
          (SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM pipeline_runs w),
          (SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a),
          (SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key) FROM storage_objects o),
          (SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id) FROM storage_object_refs r),
          (SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s))::text)""")
    def run(task,key,gate="true"):
        before=snapshot()
        got=tuple(map(int,subprocess.check_output([str(CORE),task,key],text=True,env=dict(env,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=gate),timeout=15).strip().split(",")))
        assert snapshot()==before
        return got
    def create(mode="burn_in",legacy_soft=False):
        e,j,_,_=seed.seed(False)
        task,flow=f.sql(f"SELECT task_id||':'||workflow_id FROM vr2_render_executions WHERE id='{e}'").split(':')
        asset=str(uuid4());key=f"v2/render/{task}/remote-{e}."+("mkv" if mode=="soft_sub" and not legacy_soft else "mp4")
        v=json.loads(subprocess.check_output([str(binary),"receipt",task,e,asset,mode,key],text=True))
        assert v["key_ok"]
        expected=f.literal(json.dumps(v["receipt"]))+"::jsonb"
        f.sql(f"""UPDATE tasks SET status='failed' WHERE id='{task}';
          UPDATE vr2_workflows SET state='succeeded' WHERE id='{flow}';
          UPDATE vr2_jobs SET stage='{v['stage']}',state='succeeded',external_ticket='{e}',result={expected},lease_until=NULL WHERE id='{j}';
          UPDATE operation_inbox SET lease_owner=NULL WHERE id='{j}';
          INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{asset}','{task}','{v['kind']}','{key}');
          INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{'a'*64}',5,'live',now());
          INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','workflow','{flow}','fixture');
          UPDATE render_executions SET uploaded_asset_id='{asset}',mode='{mode}',state='completed',finished_at=now(),lease_until=NULL,output_json={expected},metrics='{{}}' WHERE id='{e}';""")
        canary=temp/f"canary-{e}";canary.write_bytes(b"untouched")
        return dict(e=e,j=j,task=task,flow=flow,asset=asset,key=key,mode=mode,expected=expected,stage=v["stage"],kind=v["kind"],canary=canary)
    def check(v,object_ok=True,receipt_ok=True,attached=True,pending=False,terminal=True,busy=True):
        assert q(allowed,[f.literal(v["key"]),f.literal(v["task"])+"::uuid"])==object_ok
        got=run(v["task"],v["key"])
        want=tuple(map(int,(True,terminal,busy,object_ok,attached,receipt_ok,not attached,pending)))
        assert got==want,(got,want,v["mode"])
        assert v["canary"].read_bytes()==b"untouched"
    for mode,old in (("burn_in",False),("soft_sub",False),("soft_sub",True),("dub_burn_in",False),("other-mode",False)):
        v=create(mode,old);check(v)
        assert q(settled,[f.literal(v["j"])+"::uuid",f.literal(v["task"])+"::uuid",f.literal(v["flow"])+"::uuid",f.literal(v["stage"]),f.literal(v["e"]),v["expected"]])
        print("PASS settled original receipt",mode,old,flush=True)
    v=create();e,j,t,w,a,k,x=(v[n] for n in ("e","j","task","flow","asset","key","expected"))
    def mutate(sql,restore,reason,object_ok=True,receipt_ok=False,busy=True,pending=False):
        f.sql(sql)
        check(v,object_ok=object_ok,receipt_ok=receipt_ok,busy=busy,pending=pending)
        f.sql(restore)
        check(v)
        print("PASS",reason,flush=True)
    mutate(f"UPDATE render_executions SET output_json=output_json||'{{\"extra\":1}}' WHERE id='{e}'",f"UPDATE render_executions SET output_json={x} WHERE id='{e}'","extra receipt field")
    mutate(f"UPDATE render_executions SET output_json=jsonb_set(output_json,'{{asset_id}}',to_jsonb(upper('{a}'::text))) WHERE id='{e}'",f"UPDATE render_executions SET output_json={x} WHERE id='{e}'","noncanonical receipt UUID")
    mutate(f"UPDATE render_executions SET metrics='[]' WHERE id='{e}'",f"UPDATE render_executions SET metrics='{{}}' WHERE id='{e}'","retirement metrics nonobject")
    mutate(f"UPDATE render_executions SET lease_until=now()-interval '1 minute' WHERE id='{e}'",f"UPDATE render_executions SET lease_until=NULL WHERE id='{e}'","even expired receipt lease blocks")
    mutate(f"UPDATE render_executions SET finished_at=NULL WHERE id='{e}'",f"UPDATE render_executions SET finished_at=now() WHERE id='{e}'","unfinished execution")
    mutate(f"UPDATE render_executions SET state='uploading' WHERE id='{e}'",f"UPDATE render_executions SET state='completed' WHERE id='{e}'","uncertain upload")
    mutate(f"UPDATE operation_inbox SET status='awaiting',result_json=NULL WHERE id='{j}'",f"UPDATE operation_inbox SET status='succeeded',result_json={x} WHERE id='{j}'","completed execution but scheduler commit uncertain")
    mutate(f"UPDATE operation_inbox SET external_ticket='wrong' WHERE id='{j}'",f"UPDATE operation_inbox SET external_ticket='{e}' WHERE id='{j}'","wrong settled ticket")
    mutate(f"UPDATE operation_inbox SET lease_owner='still-owner' WHERE id='{j}'",f"UPDATE operation_inbox SET lease_owner=NULL WHERE id='{j}'","job lease owner still present")
    mutate(f"UPDATE operation_inbox SET result_json=result_json||'{{\"wrong\":true}}' WHERE id='{j}'",f"UPDATE operation_inbox SET result_json={x} WHERE id='{j}'","different settled result")
    mutate(f"UPDATE storage_objects SET manual_hold_until=now()+interval '1 hour' WHERE storage_key='{k}'",f"UPDATE storage_objects SET manual_hold_until=NULL WHERE storage_key='{k}'","manual hold",object_ok=False,receipt_ok=True)
    mutate(f"UPDATE storage_objects SET state='deleting' WHERE storage_key='{k}'",f"UPDATE storage_objects SET state='live' WHERE storage_key='{k}'","non-live object",object_ok=False,receipt_ok=True)
    mutate(f"UPDATE vr2_workflows SET state='paused' WHERE id='{w}'",f"UPDATE vr2_workflows SET state='succeeded' WHERE id='{w}'","nonsettled workflow ref",object_ok=False)
    # Distinct object without receipt tests partial/full and parent independently.
    v=create();t=v["task"];k=f"v2/raw/{t}/ordinary.mp4"
    v=dict(v,key=k)
    f.sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{k}','{'a'*64}',5,'live',now())")
    check(v,attached=False)
    f.sql(f"INSERT INTO app_settings(key,value_json) VALUES('storage.pending_delete.synthetic-native','{{\"storage_key\":\"{k}\"}}')")
    check(v,attached=False,pending=True)
    assert run(t,k,"false")==tuple([0]*8)
    assert run(str(uuid4()),k)==tuple([0]*8)
    print("PASS independent no-receipt partial/full snapshot and malformed pending ledger flagged; disabled/foreign gates",flush=True)

def references():
    db=f.initialize()
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
    allowed=re.search(r'let allowed:bool=sqlx::query_scalar\(r#"(.*?)"#\)',TERMINAL,re.S).group(1)
    task,other=str(uuid4()),str(uuid4())
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status) VALUES('{task}','local','own','failed'),('{other}','local','own','failed')")
    for kind,wanted in (("none",True),("own-task-ref",True),("foreign-task-ref",False),("own-terminal-workflow",True),("foreign-terminal-workflow",False),("foreign-asset",False),("foreign-subtitle",False),("foreign-owner-type",False)):
        k=f"v2/raw/{task}/{kind}"
        f.sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{k}','{'a'*64}',5,'live',now())")
        if kind in ("own-task-ref","foreign-task-ref","foreign-owner-type"):
            owner=task if kind!="foreign-task-ref" else other;otype="unknown" if kind=="foreign-owner-type" else "task"
            f.sql(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{k}','{otype}','{owner}','fixture')")
        if kind.endswith("terminal-workflow"):
            flow=str(uuid4());owner=task if kind.startswith("own") else other
            f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{flow}','{owner}',1,'succeeded','render'); INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{k}','workflow','{flow}','fixture')")
        if kind=="foreign-asset":f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{other}','video_raw','{k}')")
        if kind=="foreign-subtitle":f.sql(f"INSERT INTO subtitles(id,task_id,version,format,language,storage_key) VALUES('{uuid4()}','{other}',1,'srt','zh','{k}')")
        assert (f.sql(allowed.replace("$1",f.literal(k)).replace("$2",f.literal(task)+"::uuid"))=="t")==wanted
        snapshot=lambda:f.sql("SELECT md5(jsonb_build_array((SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key) FROM storage_objects o),(SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id) FROM storage_object_refs r),(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a),(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitles s))::text)")
        before=snapshot()
        got=tuple(map(int,subprocess.check_output([str(CORE),task,k],text=True,env=env,timeout=15).strip().split(",")))
        assert got==(1,1,0,int(wanted),0,1,1,0) and snapshot()==before,(kind,got)
        print("PASS exact reference gate",kind,flush=True)

if __name__=="__main__":
    try:
        if '--refs-only' in sys.argv:references()
        else:
            with tempfile.TemporaryDirectory(prefix="vr-terminal-native-") as tmp:
                p=pathlib.Path(tmp);binary=build_oracle(p);pure(binary);postgres(binary,p)
    finally:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
