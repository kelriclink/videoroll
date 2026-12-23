"""Pure C direct admission media plan vs actual Rust enqueue, no publisher worker."""
import copy,json,pathlib,subprocess,tempfile,uuid
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import bilibili_settings_differential as b
import source_recovery_differential as f

CORE=f.C.parent/"vr_bilibili_direct_core_test"
def setting(key,value):
    f.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES({f.literal(key)},{f.literal(json.dumps(value))}::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")

def fixture(root):
    task=str(uuid.uuid4())
    p1=f"v2/raw/{task}/source.mp4";p2=f"v2/dub/{task}/dub.mp4"
    srt=f"v2/sub/{task}/subtitle.srt";cover=f"v2/cover/{task}/cover.png"
    for key in (p1,p2,srt,cover):
        p=root/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(b"isolated admission fixture")
    f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) VALUES('{task}','youtube','https://youtu.be/0123456789A','authorized','rendered','rust')")
    for kind,key in (("video_final",p1),("video_raw",p1),("video_dubbed",p2),("subtitle_srt",srt),("cover_image",cover)):
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','{kind}',{f.literal(key)})")
    flow,job=uuid.uuid4(),uuid.uuid4()
    f.sql(f"INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,request_json) VALUES('{flow}','{task}',1,'rust-v2','videoroll.rust.pipeline','succeeded','{{}}'::jsonb)")
    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,workflow_id,task_id,stage,generation,
        dubbing_source_video_key,dubbing_source_srt_key,dubbing_output_video_key,dubbing_model_status,dubbing_model_job_id,dubbing_run_created_at)
        VALUES('{job}','test:dubbing:{job}','succeeded','rust-v2','{flow}','{task}','dubbing',1,{f.literal(p1)},{f.literal(srt)},{f.literal(p2)},'succeeded',gen_random_uuid(),now())""")
    return {"task_id":task,"video":{"key":p1},"meta":{"title":"synthetic licensed","typeid":171,"tags":["fixture"],"copyright":1}},p2,cover

def request(port,service,token,payload):
    key="x-videoroll-internal-token" if service else "x-videoroll-v2-internal-token"
    r=Request(f"http://127.0.0.1:{port}"+("" if service else "/api/v1")+"/bilibili/publish",
              method="POST",headers={key:token,"content-type":"application/json"},data=json.dumps(payload).encode())
    try:res=urlopen(r,timeout=20)
    except HTTPError as e:res=e
    with res:
        raw=res.read()
        try:obj=json.loads(raw)
        except ValueError:obj=None
        return res.status,obj
def inspect_plan(task):
    raw=f.sql(f"""SELECT jsonb_build_object('video',p.meta_json->'video','video_parts',p.meta_json->'video_parts',
        'parts',w.configuration->'bilibili_direct_v1'->'parts','cover_key',p.cover_key,
        'typeid_mode',p.meta_json->'typeid_mode') FROM publish_jobs p JOIN vr2_workflows w ON w.task_id=p.task_id
        AND w.configuration->'bilibili_direct_v1'->>'publish_job_id'=p.id::text WHERE p.task_id='{task}'""")
    return json.loads(raw)

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-bili-direct-core-") as tmp:
        root=pathlib.Path(tmp);instances=[]
        # Credentials and explicit enablement are fake and isolated; worker never launched.
        setting("bilibili.auth",{"cookie_enc":"dbplain:v1:SESSDATA=synthetic; bili_jct=1234567890123456"})
        setting("publish.review.settings",{"enabled":False,"blocked_words":[],"ai_rules":""})
        setting("publish.platforms",{"bilibili":True})
        env={"VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI":"true"}
        cases=[
            lambda x,p,c:None,
            lambda x,p,c:x.update(cover={"key":c},typeid_mode="meta"),
            lambda x,p,c:x.update(video_parts=[{"video":x["video"],"title":" P1中文字幕 "},{"video":{"key":p},"title":"😀"*80}],cover={"type":"storage","key":c},typeid_mode="ai_summary"),
            lambda x,p,c:x.update(force_retry=True),
            lambda x,p,c:x.update(typeid_mode="unknown"),
            lambda x,p,c:x.update(video={"type":"s3","key":"x"}),
            lambda x,p,c:x.update(video={"key":"/absolute"}),
            lambda x,p,c:x.update(video={"key":"v2/../bad"}),
            lambda x,p,c:x.update(video={"key":"v2//bad"}),
            lambda x,p,c:x.update(video={"key":"v2\\bad"}),
            lambda x,p,c:x.update(video={"key":"v2/\u0085bad"}),
            lambda x,p,c:x.update(video={"key":"x"*1025}),
            lambda x,p,c:x.update(video_parts=[{"video":x["video"],"title":"P1"}]),
            lambda x,p,c:x.update(video_parts=[{"video":{"key":p},"title":"P1"},{"video":x["video"],"title":"P2"}]),
            lambda x,p,c:x.update(video_parts=[{"video":x["video"],"title":"P1"},{"video":x["video"],"title":"P2"}]),
            lambda x,p,c:x.update(video_parts=[{"video":x["video"],"title":"  "},{"video":{"key":p},"title":"P2"}]),
            lambda x,p,c:x.update(video_parts=[{"video":x["video"],"title":"😀"*81},{"video":{"key":p},"title":"P2"}]),
            lambda x,p,c:x.update(cover={"type":"s3","key":c}),
            lambda x,p,c:x.update(cover={"key":"../x"}),
            lambda x,p,c:x.update(video={"key":None}),
            lambda x,p,c:x.update(video_parts=None),
            lambda x,p,c:x.update(force_retry=None),
            lambda x,p,c:x.update(typeid_mode=42)]
        try:
            for service in (False,True):instances.append(b.start(f.RUST,root,db,service,env))
            for service,instance in zip((False,True),instances):
                token=b.HMAC if service else f.TOKEN
                for i,change in enumerate(cases):
                    payload,p2,cover=fixture(root);change(payload,p2,cover)
                    status,body=request(instance[2],service,token,payload)
                    result=json.loads(subprocess.check_output([str(CORE)],input=json.dumps(payload),text=True))
                    assert status==result["status"],("status",service,i,status,result["status"],body)
                    if status==200:
                        assert body["state"]=="submitting"
                        actual=inspect_plan(payload["task_id"])
                        assert actual==result["plan"],("payload plan",service,i,actual,result["plan"])
                    else:
                        assert f.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{payload['task_id']}'")=="0"
                        if status in (400,409):
                            prefix="invalid input: " if status==400 else "conflict: "
                            assert body["detail"]==prefix+result["error"],("error",service,i,body,result)
                print("PASS direct media pure plan/mode/ref errors vs actual Rust admission (no worker)",service,flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
