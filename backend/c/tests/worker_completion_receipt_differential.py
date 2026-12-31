#!/usr/bin/env python3
"""Canonical native completion receipt qualification, synthetic fixture only.

Seed the already committed file/asset/ledger evidence; do not invoke ffmpeg,
real upload, external publication or production. Simulate failure in the
second transaction and legal post-GC retirement state in disposable PG18.
Use --large-file with VIDEOROLL_C_TEST_BINARY for the C-only executor check.
"""
import hashlib
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
import sys
import time
from uuid import uuid4

if __name__ == '__main__' and sys.argv[1:] == ['--large-file']:
    # The shared differential fixture resolves this path at import time.
    os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')
import worker_report_uuid_differential as report

f=report.f
DATA=b'isolated committed render bytes; no actual media decode needed'
FENCE=report.FENCE


def seed(root,mode):
    e,j,token,other=report.seed(False)
    task,flow,worker=f.sql(f"SELECT task_id||':'||workflow_id||':'||worker_id FROM vr2_render_executions WHERE id='{e}'").split(':')
    asset=str(uuid4()); model=str(uuid4())
    stage='dubbing' if mode=='dub_burn_in' else 'render'
    kind='video_dubbed' if mode=='dub_burn_in' else 'video_final'
    key=f'v2/render/{task}/remote-{e}.mp4' if mode!='noop' else f'noop-{task}.bin'
    # soft_sub intentionally exercises the supported historical MP4 key.
    path=root/key; path.parent.mkdir(parents=True,exist_ok=True); path.write_bytes(DATA)
    sha=hashlib.sha256(DATA).hexdigest()
    spec=dict(schema_version=1,render_job_id=j,task_id=task,mode=mode,request={'input_key':key if mode=='noop' else 'fixture-source.bin','dubbing_source_srt_key':'fixture-source.srt','dubbing_model_job_id':model},artifacts=[])
    f.sql(f"UPDATE vr2_jobs SET external_ticket='{e}',stage='{stage}' WHERE id='{j}'; UPDATE vr2_workflows SET current_stage='{stage}' WHERE id='{flow}'; UPDATE vr2_render_executions SET mode='{mode}',render_spec={f.literal(json.dumps(spec))}::jsonb WHERE id='{e}'")
    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{asset}','{task}','{'video_raw' if mode=='noop' else kind}','{key}','{sha}',{len(DATA)})")
    if mode!='noop':
        f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{sha}',{len(DATA)},'live',now()+interval '2 days');
          INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','workflow','{flow}','{kind}');
          UPDATE vr2_render_executions SET uploaded_asset_id='{asset}',state='uploading' WHERE id='{e}';""")
    return dict(e=e,j=j,task=task,flow=flow,worker=worker,asset=asset,model=model,key=key,path=path,token=token,other=other,mode=mode,kind=kind)


def receipt(v):
    return dict(remote_execution_id=v['e'],asset_id=None if v['mode']=='noop' else v['asset'],storage_key=v['key'],mode=v['mode'],remote_completed=True)


def snapshot(v):
    # All affected records and clocks, not just the execution state.
    return f.sql(f"""SELECT jsonb_build_array(to_jsonb(e),to_jsonb(t),to_jsonb(w),
      (SELECT jsonb_agg(to_jsonb(x) ORDER BY id) FROM operation_inbox x WHERE workflow_id=w.id),
      (SELECT jsonb_agg(to_jsonb(x) ORDER BY id) FROM workflow_events x WHERE workflow_id=w.id),
      (SELECT jsonb_agg(to_jsonb(x) ORDER BY id) FROM assets x WHERE task_id=t.id),
      (SELECT to_jsonb(x) FROM storage_objects x WHERE storage_key='{v['key']}'),
      (SELECT jsonb_agg(to_jsonb(x)) FROM storage_object_refs x WHERE storage_key='{v['key']}'))::text
      FROM render_executions e JOIN tasks t ON t.id=e.task_id JOIN pipeline_runs w ON w.id=e.workflow_id WHERE e.id='{v['e']}'""")


def projection(v):
    return json.loads(f.sql(f"""SELECT jsonb_build_object('execution',e.state,'progress',e.progress,'lease',e.lease_until,
      'receipt',e.output_json,'job',j.status,'job_receipt',j.result_json,'workflow',w.state,'stage',w.current_stage,
      'task',t.status,'assets',(SELECT jsonb_agg(jsonb_build_object('kind',a.kind,'key',a.storage_key,'size',a.size_bytes,'sha',a.sha256) ORDER BY a.kind::text) FROM assets a WHERE a.task_id=t.id),
      'refs',(SELECT count(*) FROM storage_object_refs WHERE storage_key='{v['key']}'),
      'jobs',(SELECT jsonb_agg(jsonb_build_array(x.stage,x.status) ORDER BY x.stage) FROM operation_inbox x WHERE x.workflow_id=w.id),
      'events',(SELECT jsonb_agg(jsonb_build_array(x.kind,x.details) ORDER BY x.kind) FROM workflow_events x WHERE x.workflow_id=w.id),
      'p2_model',j.dubbing_model_job_id,'p2_status',j.dubbing_model_status,'p2_input',j.dubbing_source_video_key,
      'p2_srt',j.dubbing_source_srt_key,'p2_output',j.dubbing_output_video_key)::text
      FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id JOIN pipeline_runs w ON w.id=e.workflow_id JOIN tasks t ON t.id=e.task_id WHERE e.id='{v['e']}'"""))


def normalized(v,obj):
    # Independently seeded fixture identities differ. Preserve string values
    # except known exact UUIDs and exact committed storage key.
    mapping={v[k]:k for k in ('e','j','task','flow','worker','asset','model','key')}
    if isinstance(obj,str): return mapping.get(obj,obj)
    if isinstance(obj,list): return [normalized(v,item) for item in obj]
    if isinstance(obj,dict): return {k:normalized(v,item) for k,item in obj.items()}
    return obj


def spellings(e):
    return (e.replace('-',''), '%7B'+e+'%7D', 'urn%3Auuid%3A'+e, e.upper(),
            e.replace('-','').upper(), 'URN%3AUUID%3A'+e.upper(),
            ''.join(f'%{ord(c):02X}' for c in e), ''.join(f'%{ord(c):02x}' for c in 'urn:uuid:'+e))


def exercise(port,root,mode,alias,alternate=None):
    v=seed(root,mode); e=v['e']; j=v['j']; token=v['token']
    form=e if alternate is None else spellings(e)[alternate]
    path=f'{alias}/executions/{form}/complete?ignored=%2F..%2F%3F'
    body=dict(fence_token=FENCE,output={})
    if mode!='noop': body['output_asset_id']=v['asset']
    def call(credential=token,payload=body): return report.call(port,path,credential,payload)
    before=snapshot(v)
    for credential,payload,expected in ((v['other'],body,401),('',body,401),(token,dict(body,fence_token='wrong-fence'),409),(token,dict(body,output_asset_id=str(uuid4())),409)):
        result=call(credential,payload); assert result[0]==expected,(mode,alias,result)
    assert snapshot(v)==before
    f.sql(f"UPDATE render_executions SET lease_until=now()-interval '1 minute' WHERE id='{e}'")
    before=snapshot(v); assert call()[0]==409 and snapshot(v)==before
    f.sql(f"UPDATE render_executions SET lease_until=now()+interval '10 minutes' WHERE id='{e}'")
    if mode=='dub_burn_in':
        v['path'].write_bytes(DATA+b'changed'); before=snapshot(v)
        assert call()[0]==409 and snapshot(v)==before
        v['path'].write_bytes(DATA)
    # Reject parent/task/stage ownership drift before receipt creation.
    f.sql(f"UPDATE tasks SET status='canceled' WHERE id='{v['task']}'")
    before=snapshot(v); assert call()[0]==409 and snapshot(v)==before
    f.sql(f"UPDATE tasks SET status='subtitle_ready' WHERE id='{v['task']}'")
    f.sql(f"UPDATE vr2_jobs SET external_ticket='wrong-ticket' WHERE id='{j}'")
    before=snapshot(v); assert call()[0]==409 and snapshot(v)==before
    f.sql(f"UPDATE vr2_jobs SET external_ticket='{e}' WHERE id='{j}'")
    # Inject an exception only for this fixture's scheduler success write.
    # Initial execution/receipt commit must survive; second transaction's
    # job/P2/event/next-stage writes must roll back atomically.
    f.sql(f"""CREATE FUNCTION fixture_complete_reject() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF NEW.id='{j}'::uuid AND NEW.status='succeeded' THEN RAISE EXCEPTION 'synthetic scheduler failure'; END IF; RETURN NEW; END $$;
      CREATE TRIGGER fixture_complete_reject BEFORE UPDATE ON operation_inbox FOR EACH ROW EXECUTE FUNCTION fixture_complete_reject();""")
    try:
        failed=call(); assert failed[0]==500,(mode,alias,failed)
        partial=projection(v)
        assert partial['execution']=='completed' and partial['progress']==100 and partial['lease'] is None and partial['receipt']==receipt(v),partial
        assert partial['job']=='awaiting' and partial['job_receipt'] is None and len(partial['jobs'])==1 and partial['events'] is None and partial['p2_status'] is None,partial
    finally:
        f.sql("DROP TRIGGER fixture_complete_reject ON operation_inbox; DROP FUNCTION fixture_complete_reject()")
    completed=call(); assert completed[0]==200,(mode,alias,completed)
    settled=projection(v)
    assert completed[2]['state']=='completed' and completed[2]['progress']==100 and completed[2]['lease_until'] is None
    assert settled['receipt']==settled['job_receipt']==receipt(v) and settled['job']=='succeeded' and settled['execution']=='completed'
    assert settled['refs']==1 and len(settled['jobs'])==2 and len(settled['events'])==1
    assert settled['stage']==('publish' if mode=='dub_burn_in' else 'dubbing')
    if mode=='noop':
        assert settled['task']=='rendered' and len(settled['assets'])==2
    else: assert len(settled['assets'])==1
    if mode=='dub_burn_in':
        assert settled['p2_model']==v['model'] and settled['p2_status']=='succeeded' and settled['p2_input']=='fixture-source.bin' and settled['p2_srt']=='fixture-source.srt' and settled['p2_output']==v['key']
    before=snapshot(v)
    assert call()==completed and snapshot(v)==before
    assert call(token,dict(body,fence_token='wrong-fence'))[0]==409 and snapshot(v)==before
    retired=None
    if mode!='noop':
        # Simulate legally retired already-settled historical receipt; no
        # physical GC job is invoked. Remove only this fixture's bytes.
        f.sql(f"""UPDATE vr2_workflows SET state='succeeded' WHERE id='{v['flow']}';
          UPDATE render_executions SET uploaded_asset_id=NULL,metrics=COALESCE(metrics,'{{}}'::jsonb)||'{{"resource_retired":true}}' WHERE id='{e}';
          DELETE FROM storage_object_refs WHERE storage_key='{v['key']}'; DELETE FROM storage_objects WHERE storage_key='{v['key']}'; DELETE FROM assets WHERE id='{v['asset']}';""")
        v['path'].unlink()
        before=snapshot(v)
        assert call()[0]==200 and call(token,dict(fence_token=FENCE,output={}))[0]==200 and snapshot(v)==before
        assert call(token,dict(body,output_asset_id=str(uuid4())))[0]==409 and snapshot(v)==before
        # An immutable receipt mismatch must not become a historical ack.
        f.sql(f"UPDATE operation_inbox SET result_json='{{}}' WHERE id='{j}'")
        before=snapshot(v); assert call()[0]==409 and snapshot(v)==before
        f.sql(f"UPDATE operation_inbox SET result_json=(SELECT output_json FROM render_executions WHERE id='{e}') WHERE id='{j}'")
        retired=projection(v)
        assert retired['receipt']==retired['job_receipt']==receipt(v) and retired['assets'] is None and retired['refs']==0
    return normalized(v,dict(partial=partial,settled=settled,response=completed[2],retired=retired))


def check_path_errors(ports):
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        for raw in ('bad','%FF','%E4%B8%AD','abc-def','a'*46,'12345678-1234-1234-1234-123456789abz','%7Bbad%7D','urn%3Auuid%3Abad'):
            for token in ('','0'*64):
                path=f'{alias}/executions/{raw}/complete'
                results=[report.call(port,path,token,raw_body=b'{') for port in ports]
                assert results[0]==results[1] and results[0][:2]==(400,'text/plain; charset=utf-8'),(path,results)
        e,j,token,_=report.seed(False)
        before=f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")
        for suffix in ('%3Fjunk','%23junk'):
            path=f'{alias}/executions/{e}{suffix}/complete'
            results=[report.call(port,path,token,dict(fence_token=FENCE,output={})) for port in ports]
            assert results[0]==results[1] and results[0][:2]==(400,'text/plain; charset=utf-8'),(path,results)
        assert before==f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")
        e,j,token,_=report.seed(True)
        before=f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")
        for form in spellings(e):
            results=[report.call(port,f'{alias}/executions/{form}/complete',token,dict(fence_token=FENCE,output={})) for port in ports]
            assert results[0]==results[1] and results[0][0]==401,results
        assert before==f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")
    print('PASS 36 exact malformed complete UUID diagnostics before malformed body and bearer, 16 legacy alternate-form authorization refusals unchanged',flush=True)


def large_file(instance, root):
    proc, _, port = instance
    v = seed(root, 'burn_in')
    size = 256 * 1024 * 1024
    with v['path'].open('wb') as stream:
        stream.truncate(size)
    digest = hashlib.sha256()
    chunk = bytes(1024 * 1024)
    for _ in range(256):
        digest.update(chunk)
    sha = digest.hexdigest()
    f.sql(f"UPDATE assets SET sha256='{sha}',size_bytes={size} WHERE id='{v['asset']}';"
          f"UPDATE storage_objects SET checksum_sha256='{sha}',size_bytes={size} WHERE storage_key='{v['key']}';")
    path = f"/render-workers/v1/executions/{v['e']}/complete"
    body = dict(fence_token=FENCE, output={}, output_asset_id=v['asset'])

    def hashing():
        for fd in Path(f'/proc/{proc.pid}/fd').iterdir():
            try:
                if fd.readlink() == v['path']:
                    return True
            except FileNotFoundError:
                pass
        return False

    with ThreadPoolExecutor(1) as pool:
        start = time.monotonic()
        pending = pool.submit(report.call, port, path, v['token'], body)
        while not hashing():
            assert not pending.done(), pending.result()
            time.sleep(.001)
        timings = []
        for _ in range(5):
            assert not pending.done()
            now = time.monotonic()
            assert f.request(port, '/health')[0] == 200
            timings.append(round((time.monotonic() - now) * 1000, 2))
        result = pending.result()
        elapsed = (time.monotonic() - start) * 1000
        assert result[0] == 200 and projection(v)['job'] == 'succeeded', result
        print('256 MiB completion ms', round(elapsed, 2), 'health ms', timings)
        assert max(timings) < 50, timings


def main():
    alternate=sys.argv[1:]==['--alternate-uuid']
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix='vr-completion-receipt-') as d:
            root=Path(d); instances=[]
            try:
                if sys.argv[1:]==['--large-file']:
                    instances.append(f.start(f.C,root,db))
                    large_file(instances[0],root)
                    return
                for binary in (f.RUST,f.C): instances.append(f.start(binary,root,db))
                n=0
                for alias in ('/render-workers/v1','/api/render-workers/v1'):
                    for mode in ('noop','burn_in','soft_sub','dub_burn_in'):
                        results=[exercise(i[2],root,mode,alias,n if alternate else None) for i in instances]
                        n+=1
                        assert results[0]==results[1],(alias,mode,results)
                        print(f'PASS {alias} {mode} {"alternate UUID" if alternate else "canonical"} completion, post-commit scheduler failure, recovery/replay, owner/lease/asset/parent gates and retirement',flush=True)
                if alternate: check_path_errors([i[2] for i in instances])
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=='__main__':main()
