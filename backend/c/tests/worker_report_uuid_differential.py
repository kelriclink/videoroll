#!/usr/bin/env python3
"""Exact UUID extraction for worker execution progress/heartbeat/cancel.

Only the disposable full-schema PostgreSQL fixture; native and legacy
worker credentials synthetic, with legacy opt-in explicitly enabled.
Business error/message and dynamically generated timestamp spellings
outside the UUID extractor are not changed by this scope.
"""
from datetime import datetime
import hashlib
import json
from pathlib import Path
import secrets
import subprocess
import tempfile
import sys
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import source_recovery_differential as f

FENCE="isolated-fence-1234"
BODY=dict(fence_token=FENCE,progress=33,metrics={"fps":45},stage="render")


def call(port,path,token="",body=None,raw_body=None):
    headers={"Authorization":"Bearer "+token} if token else {}
    if body is not None or raw_body is not None:
        headers["Content-Type"]="application/json"
    payload=raw_body if raw_body is not None else json.dumps(body).encode() if body is not None else None
    try: response=urlopen(Request(f"http://127.0.0.1:{port}"+path,data=payload,headers=headers),timeout=12)
    except HTTPError as error: response=error
    with response:
        media=response.headers.get("content-type")
        raw=response.read()
        return response.status,media,json.loads(raw) if media=="application/json" else raw


def seed(legacy):
    task,flow,job,e,worker,other=map(str,(uuid4() for _ in range(6)))
    token=("vrw_" if legacy else "")+secrets.token_hex(32)
    outsider=("vrw_" if legacy else "")+secrets.token_hex(32)
    hash1=hashlib.sha256(token.encode()).hexdigest(); hash2=hashlib.sha256(outsider.encode()).hexdigest()
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','subtitle_ready','{'python' if legacy else 'rust'}')")
    if legacy:
        f.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,credential_hash,runtime_engine) VALUES('{worker}','{worker}','Fixture','linux','{hash1}','python'),('{other}','{other}','Other','linux','{hash2}','python');
          INSERT INTO render_jobs(id,task_id,status,lease_owner) VALUES('{job}','{task}','running','render-worker:{e}');
          INSERT INTO render_executions(id,render_job_id,worker_id,state,fence_token,lease_until,runtime_engine) VALUES('{e}','{job}','{worker}','claimed','{FENCE}',now()+interval '10 minutes','python');""")
    else:
        f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state) VALUES('{flow}','{task}',1,'render','running');
          INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state) VALUES('{job}','{task}','{flow}',1,'render','{job}','awaiting');
          INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash) VALUES('{worker}','{worker}','Fixture','linux','{hash1}'),('{other}','{other}','Other','linux','{hash2}');
          INSERT INTO vr2_render_executions(id,job_id,workflow_id,task_id,worker_id,state,fence_token,lease_until) VALUES('{e}','{job}','{flow}','{task}','{worker}','running','{FENCE}',now()+interval '10 minutes');""")
    return e,job,token,outsider


def exercise(ports,legacy):
    e,job,token,outsider=seed(legacy)
    forms=(e,e.upper(),e.replace("-",""),"%7B"+e+"%7D","urn%3Auuid%3A"+e,"URN%3AUUID%3A"+e.upper(),"".join(f"%{ord(c):02X}" for c in e))
    invalid=("bad",e[:-1]+"z",e[:-1],"a"*46,"abc-def","%E4%B8%AD","%FF","%7Bbad%7D", "urn%3Auuid%3Abad",e+"%3Fjunk", e+"%23junk")
    def snapshot():
        table="render_jobs" if legacy else "vr2_jobs"
        return f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM {table} x WHERE id='{job}'))::text")
    def reset(expired=False):
        deadline="-interval '1 minute'" if expired else "+interval '10 minutes'"
        f.sql(f"UPDATE render_executions SET progress=0,metrics='{{}}',state='{'claimed' if legacy else 'running'}',lease_until=now(){deadline} WHERE id='{e}'")
        if legacy: f.sql(f"UPDATE render_jobs SET progress=0,heartbeat_at=NULL,lease_until=NULL WHERE id='{job}'")
    def updated():
        # Actual clocks differ between sequential requests. Check lease duration
        # precisely against the transaction's updated_at and returned value.
        row=json.loads(f.sql(f"SELECT jsonb_build_object('progress',progress,'metrics',metrics,'state',state,'lease',lease_until,'clock',updated_at,'heartbeat',heartbeat_at)::text FROM render_executions WHERE id='{e}'"))
        lease=datetime.fromisoformat(row['lease']); clock=datetime.fromisoformat(row['clock']); assert (lease-clock).total_seconds()==(180 if legacy else 240)
        assert row['progress']==33 and row['metrics']==BODY['metrics'] and row['state']=='running'
        if legacy:
            jobrow=json.loads(f.sql(f"SELECT jsonb_build_object('progress',progress,'heartbeat',heartbeat_at,'lease',lease_until)::text FROM render_jobs WHERE id='{job}'"))
            assert jobrow==dict(progress=33,heartbeat=row['heartbeat'],lease=row['lease'])
        return lease
    count=0
    for alias in ("/render-workers/v1","/api/render-workers/v1"):
        def path(value,suffix): return alias+"/executions/"+value+"/"+suffix
        for form in forms:
            for suffix in ('heartbeat','progress'):
                p=path(form,suffix)+"?ignored=%2F..%2F%3F"
                results=[]
                for port in ports:
                    reset(); status,media,result=call(port,p,token,BODY)
                    assert status==200 and media=="application/json",(legacy,p,status,result)
                    assert datetime.fromisoformat(result.pop('lease_until'))==updated()
                    results.append(result)
                assert results[0]==results[1],(legacy,p,results)
                assert results[0]['id']==e and results[0]['progress']==33
                count+=1
                # Wrong or absent owner and stale fence cannot renew the lease
                # even when alternate UUID syntax is accepted.
                before=snapshot()
                for cred,body,expected in ((outsider,BODY,401),("",BODY,401),(token,dict(BODY,fence_token="wrong-fence-12345"),409)):
                    a,b=[call(port,p,cred,body) for port in ports]
                    assert a[0]==b[0]==expected,(legacy,p,a,b)
                    if expected==401: assert a==b
                    count+=1
                assert snapshot()==before
            p=path(form,'cancel')
            before=snapshot(); a,b=[call(port,p,token) for port in ports]
            assert a==b==(200,"application/json",{"cancel_requested":False,"reason":None}) and snapshot()==before,(legacy,p,a,b)
            count+=1
        before=snapshot()
        for value in invalid:
            for suffix in ('heartbeat','progress','cancel'):
                p=path(value,suffix)
                # Even invalid body and absent authorization may not win over
                # Path<Uuid> diagnostics. GET has no body extractor.
                for cred in ('',token):
                    raw=b'{' if suffix!='cancel' else None
                    a,b=[call(port,p,cred,raw_body=raw) for port in ports]
                    assert a==b and a[:2]==(400,"text/plain; charset=utf-8"),(legacy,p,a,b)
                    count+=1
        assert snapshot()==before
        reset(expired=True); before=snapshot()
        for form in forms:
            a,b=[call(port,path(form,'heartbeat'),token,BODY) for port in ports]
            assert a[0]==b[0]==409
            a,b=[call(port,path(form,'cancel'),token) for port in ports]
            assert a==b and a[0]==200 and a[2]['cancel_requested']==legacy
            count+=2
        assert snapshot()==before
        reset()
    print(f"PASS {count} worker report UUID cases ({'legacy' if legacy else 'native'}); exact extractor+cancel/owner response, lease/progress/metrics and no rejected row mutation",flush=True)


def disabled_gate(ports):
    e,j,token,_=seed(True)
    def snapshot():
        return f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")
    before=snapshot()
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        for form in (e,e.replace('-',''),'%7B'+e+'%7D'):
            for suffix in ('heartbeat','progress'):
                results=[call(port,f'{alias}/executions/{form}/{suffix}',token,BODY) for port in ports]
                assert all(r[0]==409 for r in results),results
    assert before==snapshot()
    print('PASS legacy V1 write opt-in disabled: 12 canonical/alternate UUID paths blocked, no execution/job row mutation',flush=True)


def main():
    off=sys.argv[1:]==['--disabled-gate']
    original=f.env_for
    if not off:
        f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="true")
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-worker-report-uuid-") as d:
            root=Path(d); instances=[]
            try:
                for binary in (f.RUST,f.C): instances.append(f.start(binary,root,db))
                ports=[i[2] for i in instances]
                if off: disabled_gate(ports)
                else:
                    for legacy in (False,True): exercise(ports,legacy)
            finally:
                for instance in reversed(instances): f.stop(instance)
    finally:
        if f.created: subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        f.env_for=original


if __name__=="__main__": main()
