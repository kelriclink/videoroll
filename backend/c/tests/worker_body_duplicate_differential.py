#!/usr/bin/env python3
"""Fail closed on duplicate known serde struct keys in worker callbacks.

The real Rust rejection includes source line/column; C deliberately
retains its generic 422 JSON body rather than simulating these positions.
Only top-level fields of ExecutionComplete/ExecutionFail are restricted.
"""
import json
from pathlib import Path
import subprocess
import tempfile
import worker_body_mime_differential as mime
import worker_failure_fence_differential as failure
import worker_completion_receipt_differential as completion

f=failure.f


def obj(pairs):
    # Preserve duplicate key order rather than serialize a Python dict.
    return b'{'+b','.join(json.dumps(k).encode()+b':'+json.dumps(v).encode() for k,v in pairs)+b'}'


def payloads(action):
    fields=[('fence_token',failure.report.FENCE)]
    if action=='fail':
        fields += [('error','fixture stop'),('retryable',True)]
        duplicates={'fence_token':'wrong-fence','error':'','retryable':False}
    else:
        fields += [('output',{}),('output_asset_id',None)]
        duplicates={'fence_token':'wrong-fence','output':[],'output_asset_id':'12345678-1234-1234-1234-123456789abc'}
    normal=dict(fields)
    for key,other in duplicates.items():
        rest=[(k,v) for k,v in fields if k!=key]
        # Correct first vs conflicting first, and semantically identical
        # duplicate still invalid in derive-Serde.
        for first,second in ((normal[key],other),(other,normal[key]),(normal[key],normal[key])):
            yield key,obj(rest+[(key,first),(key,second)])
    # Repeated decoded field under a different JSON escape spelling.
    yield 'fence_token',obj(fields)[:-1]+b',"fence_\\u0074oken":"wrong-fence"}'
    # Known key duplicates at a large object tail must still be found in
    # linear scans; bounded unknown keys stay ignored by original serde.
    huge=fields+[(f'unknown_{i}',i) for i in range(3000)]+[('fence_token','wrong-fence')]
    yield 'fence_token',obj(huge)


def run(root,ports):
    count=0
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        for action in ('complete','fail'):
            if action=='fail':
                e,j,token,other=failure.seed('paused')
                def snapshot():return failure.snapshot(e,j)
                normal=[('fence_token',failure.report.FENCE),('error','fixture stop'),('retryable',True)]
            else:
                v=completion.seed(root,'noop'); e=v['e'];token=v['token'];other=v['other']
                def snapshot():return completion.snapshot(v)
                normal=[('fence_token',failure.report.FENCE),('output',{}),('output_asset_id',None)]
            request=f'{alias}/executions/{e}/{action}'
            before=snapshot()
            for key,payload in payloads(action):
                for cred in (token,other,''):
                    a,b=[mime.raw(port,request,payload,'application/json',cred) for port in ports]
                    assert a[:2]==(422,'text/plain; charset=utf-8') and f'duplicate field `{key}`'.encode() in a[2],(action,key,a)
                    assert b==(422,'application/json',{'detail':'invalid render worker request'}),(action,key,b)
                    count+=1
            assert snapshot()==before
            # MIME and path extraction run first; duplicate payload must not
            # override these diagnostics or trigger a callback.
            key,payload=next(payloads(action))
            assert [mime.raw(port,request,payload,'text/plain',token) for port in ports]==[mime.MISSING,mime.MISSING]
            results=[mime.raw(port,f'{alias}/executions/bad/{action}',payload,'application/json',token) for port in ports]
            assert results[0]==results[1] and results[0][:2]==(400,'text/plain; charset=utf-8')
            # Syntactically incomplete JSON is still denied; Rust400 and
            # generic C422 error class/detail are a separate known gap.
            malformed=obj(normal)[:-1]+b',"unknown":'
            for credential in (token,''):
                results=[mime.raw(port,request,malformed,'application/json',credential) for port in ports]
                assert results[0][0]==400 and results[1][0]==422,results
            assert snapshot()==before
            count+=4
            # Unknown duplicates are ignored by the typed struct; nested
            # known-looking keys are data, not top-level callback fields.
            # Real successful requests use independently seeded fixture rows.
            allowed=obj(normal)[:-1]+b',"unknown":1,"unknown":2,"nested":{"fence_token":"shadow","fence_token":"shadow2"}}'
            for port in ports:
                if action=='fail':
                    e2,j2,t2,_=failure.seed('paused')
                    result=mime.raw(port,f'{alias}/executions/{e2}/fail',allowed,'application/json',t2)
                    assert result[0]==200 and result[2]['state']=='paused' and not failure.semantic(e2,j2)['leased'],result
                else:
                    v2=completion.seed(root,'noop')
                    # Output itself is an opaque serde_json::Value object.
                    # Duplicate nested fields in it are not struct duplicates.
                    allowed_output=allowed.replace(b'"output":{}',b'"output":{"fence_token":1,"fence_token":2}')
                    result=mime.raw(port,f'{alias}/executions/{v2["e"]}/complete',allowed_output,'application/json',v2['token'])
                    p=completion.projection(v2)
                    assert result[0]==200 and p['receipt']==p['job_receipt']==completion.receipt(v2),result
            count+=1
    print(f'PASS {count} paired duplicate admission checks; exact status/priority and unchanged denied rows, unknown/nested duplicates still accepted, intentional generic C422 detail',flush=True)


def main():
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix='vr-worker-duplicate-') as d:
            root=Path(d); instances=[]
            try:
                for binary in (f.RUST,f.C):instances.append(f.start(binary,root,db))
                run(root,[i[2] for i in instances])
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=='__main__':main()
