#!/usr/bin/env python3
"""Exact worker artifact Path<(Uuid,String)> extraction vs isolated Rust.

Direct fixture only: no production, no raw slash/dot ingress qualification.
Both APIs share a disposable full-schema PG and synthetic binary artifact.
"""
import hashlib
import json
from pathlib import Path
import secrets
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import source_recovery_differential as fixture

KEYS=("content-type","accept-ranges","content-length","content-range","x-content-type-options")


def call(port,path,credential="",range_header=None):
    headers={"Authorization":"Bearer "+credential} if credential else {}
    if range_header: headers["Range"]=range_header
    try: response=urlopen(Request(f"http://127.0.0.1:{port}"+path,headers=headers),timeout=10)
    except HTTPError as error: response=error
    with response:
        status=response.status
        body=response.read()
        # Rust and C error JSON value and media type match; transport
        # JSON field serialization order is not a contract.
        if response.headers.get("content-type")=="application/json": body=json.loads(body)
        keys=KEYS if status in (200,206) else ("content-type",)
        return status,body,{k:response.headers.get(k) for k in keys}


def exercise(root,ports):
    token=secrets.token_hex(32)
    other_token=secrets.token_hex(32)
    task,flow,job,execution,worker,other=map(str,(uuid4() for _ in range(6)))
    data=bytes(range(128))
    key="fixture.bin"
    (root/key).write_bytes(data)
    spec=dict(schema_version=1,render_job_id=job,task_id=task,mode="noop",request={},
              artifacts=[dict(role="input",storage_key=key,size_bytes=len(data),sha256=hashlib.sha256(data).hexdigest(),download_url=f"/render-workers/v1/executions/{execution}/artifacts/input")])
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','subtitle_ready','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{flow}','{task}',1,'running','render');
        INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state) VALUES('{job}','{task}','{flow}',1,'render','{job}','awaiting');
        INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash) VALUES
        ('{worker}','artifact-owner','Fixture','linux','{hashlib.sha256(token.encode()).hexdigest()}'),
        ('{other}','artifact-other','Fixture','linux','{hashlib.sha256(other_token.encode()).hexdigest()}');
        INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,worker_id,state,attempt,mode,lease_until,render_spec)
        VALUES('{execution}','{job}','{task}','{flow}','{worker}','running',1,'noop',now()+interval '30 minutes',{fixture.literal(json.dumps(spec))}::jsonb);""")
    def snapshot():
        return fixture.sql(f"SELECT to_jsonb(e)::text FROM vr2_render_executions e WHERE id='{execution}'")
    count=0
    def exact(path,credential="",range_header=None,expected=200):
        nonlocal count
        a,b=[call(port,path,credential,range_header) for port in ports]
        assert a==b and a[0]==expected,(path,credential==token,range_header,a,b)
        count+=1
        return b
    forms=(execution,execution.upper(),execution.replace("-",""),execution.replace("-","").upper(),
           "%7B"+execution+"%7D","urn%3Auuid%3A"+execution,"URN%3AUUID%3A"+execution.upper(),
           "".join(f"%{ord(c):02X}" for c in execution),"".join(f"%{ord(c):02x}" for c in "urn:uuid:"+execution))
    invalid=("bad",execution[:-1]+"z",execution[:-1],"a"*46,"abc-def", "%E4%B8%AD", "%FF", "%7Bbad%7D", "urn%3Auuid%3Abad",execution+"%3Fjunk",execution+"%23junk")
    for alias in ("/render-workers/v1","/api/render-workers/v1"):
        prefix=alias+"/executions/"
        def path(value,role="input"):
            return prefix+value+"/artifacts/"+role
        before=snapshot()
        for form in forms:
            p=path(form,"%69nput")+"?probe=%2F..%2F%3F"
            assert exact(p,token)[1]==data
            assert exact(p,token,"bytes=5-10",206)[1]==data[5:11]
            exact(p,expected=401)
            exact(p,other_token,expected=401)
            exact(p,token,"bytes=999-",400)
        for value in invalid:
            for cred in ("",token):
                result=exact(path(value),cred,expected=400)
                assert result[2]["content-type"]=="text/plain; charset=utf-8"
        for value in (execution,"bad","%FF"):
            for role in ("%FF","%C0%80","%E2%82"):
                for cred in ("",token):
                    exact(path(value,role),cred,expected=400)
        exact(path(execution,"missing"),token,expected=404)
        exact(path(execution,"missing"),other_token,expected=401)
        exact(path(str(uuid4())),token,expected=401)
        assert snapshot()==before
        fixture.sql(f"UPDATE vr2_render_executions SET lease_until=now()-interval '1 minute' WHERE id='{execution}'")
        expired=snapshot()
        for form in forms:
            exact(path(form),token,expected=409)
            exact(path(form),other_token,expected=401)
        assert snapshot()==expired
        fixture.sql(f"UPDATE vr2_render_executions SET lease_until=now()+interval '30 minutes' WHERE id='{execution}'")
    print(f"PASS {count} exact worker artifact UUID/UTF-8/auth/lease and binary responses; execution rows unchanged",flush=True)


def main():
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-artifact-uuid-") as directory:
            root=Path(directory)
            instances=[]
            try:
                for binary in (fixture.RUST,fixture.C): instances.append(fixture.start(binary,root,db))
                exercise(root,[v[2] for v in instances])
            finally:
                for instance in reversed(instances): fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__": main()
