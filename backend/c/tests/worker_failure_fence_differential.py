#!/usr/bin/env python3
"""Native failure fence safety and known Rust/C retry response difference.

No production. Uses the report fixture's random PG18 setup / worker auth.
Only canonical path UUIDs supported by both implementations; completion
and failure alternate-path support deliberately not enabled here.
"""
import json
from pathlib import Path
import subprocess
import tempfile
import worker_report_uuid_differential as report

f=report.f


def seed(state='running',stored=report.FENCE,attempt=1):
    e,j,token,other=report.seed(False)
    f.sql(f"UPDATE vr2_jobs SET external_ticket='{e}' WHERE id='{j}'; UPDATE render_executions SET state='{state}',fence_token={f.literal(stored)},attempt={attempt} WHERE id='{e}'")
    return e,j,token,other


def snapshot(e,j):
    return f.sql(f"""SELECT jsonb_build_array(to_jsonb(e),to_jsonb(j),to_jsonb(w),to_jsonb(t),
        (SELECT COALESCE(jsonb_agg(to_jsonb(v) ORDER BY id),'[]'::jsonb) FROM vr2_events v WHERE v.workflow_id=w.id),
        (SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]'::jsonb) FROM assets a WHERE a.task_id=t.id))::text
        FROM render_executions e JOIN vr2_jobs j ON j.id=e.job_id JOIN vr2_workflows w ON w.id=e.workflow_id
        JOIN tasks t ON t.id=e.task_id WHERE e.id='{e}' AND j.id='{j}'""")


def semantic(e,j):
    return json.loads(f.sql(f"""SELECT jsonb_build_object('execution',e.state,'worker_present',e.worker_id IS NOT NULL,
      'fence',e.fence_token,'leased',e.lease_until IS NOT NULL,'finished',e.finished_at IS NOT NULL,
      'job',j.state,'job_error',j.last_error,'flow',w.state,'flow_error',w.last_error,
      'task',t.status,'task_error',t.error_code,'error',e.last_error)::text
      FROM vr2_render_executions e JOIN vr2_jobs j ON j.id=e.job_id JOIN vr2_workflows w ON w.id=e.workflow_id
      JOIN tasks t ON t.id=e.task_id WHERE e.id='{e}' AND j.id='{j}'"""))


def run(ports):
    count=0
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        # Empty stored fence must NEVER authorize active failure/retry or a
        # stop acknowledgment, even for the correct enrolled worker.
        for state in ('running','uploading','paused','canceled'):
            e,j,token,outsider=seed(state,'')
            path=f'{alias}/executions/{e}/fail'
            before=snapshot(e,j)
            for credential,expected in ((token,409),(outsider,401),('',401)):
                for retryable in (True,False):
                    payload=dict(fence_token='',error='fixture empty fence',retryable=retryable)
                    a,b=[report.call(port,path,credential,payload) for port in ports]
                    assert a[0]==b[0]==expected,(alias,state,a,b)
                    if expected==401: assert a==b
                    count+=1
            assert snapshot(e,j)==before,(alias,state)
        # Nonempty fence, wrong/empty received and expired active lease remain
        # rejected; valid stopped acknowledgement still clears the old lease.
        for expired in (False,True):
            e,j,token,_=seed()
            if expired: f.sql(f"UPDATE render_executions SET lease_until=now()-interval '1 minute' WHERE id='{e}'")
            before=snapshot(e,j)
            for fence in ('','wrong-fence',report.FENCE) if expired else ('','wrong-fence'):
                a,b=[report.call(port,f'{alias}/executions/{e}/fail',token,dict(fence_token=fence,error='fixture reject')) for port in ports]
                assert a[0]==b[0]==409,(a,b)
                count+=1
            assert snapshot(e,j)==before
        for stopped in ('paused','canceled'):
            semantic_results=[]
            for port in ports:
                e,j,token,_=seed(stopped)
                result=report.call(port,f'{alias}/executions/{e}/fail',token,dict(fence_token=report.FENCE,error='fixture stop'))
                assert result[0]==200 and result[2]['state']==stopped and result[2]['lease_until'] is None,result
                semantic_results.append(semantic(e,j))
            assert semantic_results[0]==semantic_results[1]
            count+=1
        # Real worker retry commits queued state then Rust's non-null Uuid
        # response extraction errors. Do not copy that post-commit reporting
        # defect: safe C acknowledgement has null worker_id and no lease.
        for retryable,attempt in ((True,1),(False,1),(True,5)):
            results=[]
            responses=[]
            for port in ports:
                e,j,token,_=seed(attempt=attempt)
                result=report.call(port,f'{alias}/executions/{e}/fail',token,dict(fence_token=report.FENCE,error='fixture error',retryable=retryable))
                responses.append(result)
                results.append(semantic(e,j))
            assert results[0]==results[1],(alias,retryable,attempt,results)
            retrying=retryable and attempt<5
            if retrying:
                assert responses[0][0]==500 and responses[1][0]==200 and responses[1][2]['worker_id'] is None and responses[1][2]['fence_token']=='' and responses[1][2]['state']=='queued',responses
                assert results[1]['execution']=='queued' and results[1]['job']=='awaiting' and results[1]['flow']=='running' and not results[1]['leased']
            else:
                assert responses[0][0]==responses[1][0]==200 and results[1]['execution']==results[1]['job']==results[1]['flow']==results[1]['task']=='failed'
            count+=1
        # Legacy credential must not reach native completion/failure routes,
        # even when legacy report writes are separately explicitly enabled.
        e,j,token,_=report.seed(True)
        before=f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")
        for suffix,body in (('fail',dict(fence_token=report.FENCE,error='legacy no access')),('complete',dict(fence_token=report.FENCE,output={}))):
            results=[report.call(port,f'{alias}/executions/{e}/{suffix}',token,body) for port in ports]
            assert results[0]==results[1] and results[0][0]==401,results
            count+=1
        assert f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")==before
    print(f'PASS {count} paired worker failure fence and terminal/retry cases; known Rust post-commit retry 500 preserved as documented safe C acknowledgement difference',flush=True)


def main():
    env=f.env_for
    f.env_for=lambda root,db:dict(env(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL='true')
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix='vr-failure-fence-') as d:
            root=Path(d); instances=[]
            try:
                for binary in (f.RUST,f.C): instances.append(f.start(binary,root,db))
                run([i[2] for i in instances])
            finally:
                for instance in reversed(instances): f.stop(instance)
    finally:
        if f.created: subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        f.env_for=env


if __name__=='__main__': main()
