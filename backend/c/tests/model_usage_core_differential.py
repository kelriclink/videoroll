"""C typed usage writer vs Rust /subtitle/translate/test in isolated PG18.
Both clients only talk to local synthetic model. No production DB or service.
"""
import json,pathlib,subprocess,tempfile,threading,secrets,os,uuid
import source_recovery_differential as f
from model_provider_core_differential import start,request
from bilibili_type_core_differential import setting
from model_client_core_differential import QuietServer,Mock,SUCCESS,MESSAGE

CORE=f.C.parent/"vr_model_usage_core_test"

def latest():
    raw=f.sql("""SELECT jsonb_build_object('task_id',task_id,'provider',provider,'model',model,'operation',operation,
       'success',success,'status',status_code,'input',input_tokens,'output',output_tokens,'total',total_tokens,
       'cost',estimated_cost_microusd,'error',error_type,'message',error_message) FROM ai_usage_events ORDER BY created_at DESC,id DESC LIMIT 1""")
    return json.loads(raw)

def count():return int(f.sql("SELECT count(*) FROM ai_usage_events"))

def core(db,guard,url,model="m",operation="subtitle_translate_test",endpoint=None,task=None):
    args=[str(CORE),url,model,operation]
    if endpoint or task:args.append(endpoint or url)
    if task:args.append(task)
    env=dict(os.environ,VR_MODEL_USAGE_TEST_DSN=db,VR_MODEL_USAGE_TEST_GUARD=guard)
    return json.loads(subprocess.check_output(args,env=env,text=True,timeout=15))

def response(usage):
    value={"choices":[{"message":{"content":MESSAGE}}]}
    if usage is not None:value["usage"]=usage
    return json.dumps(value).encode()

def main():
    db=f.initialize();guard=secrets.token_hex(16);setting("test.model_usage.guard",{"nonce":guard})
    mock=QuietServer(("127.0.0.1",0),Mock);mock.requests=[]
    thread=threading.Thread(target=mock.serve_forever,daemon=True);thread.start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}";url=origin+"/v1/chat/completions"
    profile={"translate_provider":"openai","translate_model_provider_id":"fixture","translate_model_id":"m"}
    catalog={"providers":[{"id":"fixture","base_url":origin+"/v1","api_key_enc":"dbplain:v1:synthetic-model-key","models":[{"id":"m"}]}]}
    setting("subtitle.auto_profile",profile);setting("subtitle.model_providers",catalog)
    def rate(a,b):return {"input_per_million_usd":a,"output_per_million_usd":b}
    def pricing(a,b):return {"models":{"127.0.0.1:m":rate(a,b)}}
    cases=[
      ({"prompt_tokens":123,"completion_tokens":77},pricing(2,4),200,None,554),
      ({"prompt_tokens":0,"input_tokens":100,"completion_tokens":-1,"output_tokens":100},pricing(1,1),200,None,100),
      ({"prompt_tokens":"5","input_tokens":3,"completion_tokens":2,"total_tokens":7},pricing(.5,.5),200,None,2),
      ({"input_tokens":1,"output_tokens":2},pricing(.5,0),200,None,0),
      ({"input_tokens":3,"output_tokens":2},pricing(.5,0),200,None,2),
      ({"input_tokens":5,"output_tokens":0},pricing(.5,0),200,None,2),
      ({"input_tokens":7,"output_tokens":0},pricing(.5,0),200,None,4),
      ({"prompt_tokens":2**63+1,"input_tokens":3,"completion_tokens":2},pricing(1,1),200,None,None),
      ({"prompt_tokens":2**31,"completion_tokens":2**31,"total_tokens":-1},pricing(1,1),200,None,None),
      ({"prompt_tokens":1.5,"input_tokens":3,"completion_tokens":2},pricing(1,1),200,None,5),
      ({"prompt_tokens":-2,"completion_tokens":-4},pricing(1,1),200,None,None),
      ({"prompt_tokens":1,"completion_tokens":2},{"models":{"m":rate(2,3)}},200,None,8),
      ({"prompt_tokens":1,"completion_tokens":2},{"models":{"127.0.0.1:m":None,"m":rate(2,3)}},200,None,None),
      ({"prompt_tokens":1,"completion_tokens":2},{"models":{"127.0.0.1:m":rate(-1,2)}},200,None,None),
      ({"prompt_tokens":1,"completion_tokens":2},{"models":{"m":rate("1",2)}},200,None,None),
      ({"prompt_tokens":1,"completion_tokens":2},{},200,None,None),
      ({"prompt_tokens":1},pricing(1,2),200,None,None),
      (None,pricing(1,2),200,None,None),
      ({"prompt_tokens":1,"completion_tokens":0},pricing(2**63,0),200,None,2**63-1),
      ({"prompt_tokens":1,"completion_tokens":0},pricing(2**64,0),200,None,None),
      (None,pricing(1,2),400,b'{"error":{"message":"private upstream"}}',None),
      (None,{},429,b'{"error":{"message":"private upstream"}}',None),
      (None,{},200,b'not-json',None),
    ]
    with tempfile.TemporaryDirectory(prefix="vr-model-usage-") as tmp:
      root=pathlib.Path(tmp);instances=[]
      try:
        for service in (False,True):instances.append(start(root,db,service))
        for service,instance in zip((False,True),instances):
          for i,(usage,price,status,raw,reported) in enumerate(cases):
            setting("ai.usage.pricing",price)
            mock.response=(status,"application/json",response(usage) if raw is None else raw,"normal",{})
            before=count()
            http,body=request(instance[2],service)
            assert http==(200 if status==200 and raw is None else 502)
            assert count()==before+1
            rust=latest()
            result=core(db,guard,url)
            assert result["written"] and result["reported_cost"]==reported,("reported",service,i,result,reported)
            assert count()==before+2
            c=latest()
            assert rust==c,("row",service,i,rust,c)
            assert "private upstream" not in json.dumps(c)
          print("PASS actual Rust/C per-attempt AI usage SQL rows, price precedence, ties-even, nulls, saturation",service,flush=True)
        # Host-only provider, character-not-byte label truncation, foreign key task,
        # no prompt or endpoint path/query credentials in row.
        task=str(uuid.uuid4())
        f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','youtube','authorized','created','rust')")
        mock.response=(200,"application/json",SUCCESS,"normal",{})
        setting("ai.usage.pricing",{})
        model="😀"*300;op="技"*100
        result=core(db,guard,url,model,op,"https://user:secret@example.cerebras.test/v1?private=synthetic",task)
        assert result["written"]
        row=latest()
        assert row["task_id"]==task and row["provider"]=="cerebras" and row["model"]==model[:255] and row["operation"]==op[:96]
        assert "secret" not in json.dumps(row) and "private" not in json.dumps(row)
        # One row per attempt; constraint failure is fail-soft for valid model result.
        f.sql("""CREATE FUNCTION test_reject_usage() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'synthetic usage failure'; END; $$;
            CREATE TRIGGER test_reject_usage BEFORE INSERT ON ai_usage_events FOR EACH ROW EXECUTE FUNCTION test_reject_usage()""")
        before=count()
        http,body=request(instances[0][2],False)
        assert http==200 and body=={"translated_text":"translated"}
        c=core(db,guard,url)
        assert c["outcome"]==1 and not c["written"] and count()==before
        print("PASS redacted host/labels/task reference and best-effort telemetry failure")
      finally:
        for instance in reversed(instances):f.stop(instance)
        mock.shutdown();mock.server_close()
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
