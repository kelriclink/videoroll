#!/usr/bin/env python3
"""Raw worker Authorization first-field and NUL/control safety.

Real isolated Rust/C, synthetic fixture credentials/data; no actual media,
publication, production, or output transfer completion. Partial upload
only checks authorization before temporary file creation and disconnect.
"""
import hashlib
import http.client
import json
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
import time
from uuid import uuid4
import worker_report_uuid_differential as report
import worker_failure_fence_differential as failure
import worker_completion_receipt_differential as completion

f=report.f
BOOTSTRAP='isolated-worker-bootstrap-authorization'
UNAUTHORIZED=(401,'application/json',{'detail':'not authorized'})


def raw(port,method,path,fields,body=None):
    # No Content-Length on GET: preserve actual bodyless worker transport.
    data=f'{method} {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n'.encode()
    if body is not None:
        payload=json.dumps(body).encode() if not isinstance(body,bytes) else body
        data+=f'Content-Type: application/json\r\nContent-Length: {len(payload)}\r\n'.encode()
    else: payload=b''
    data+=b''.join(b'Authorization: '+value+b'\r\n' for value in fields)+b'\r\n'+payload
    with socket.create_connection(('127.0.0.1',port),timeout=12) as sock:
        sock.sendall(data)
        try:
            r=http.client.HTTPResponse(sock);r.begin();media=r.getheader('content-type');value=r.read()
            return r.status,media,json.loads(value) if media=='application/json' else value
        except (OSError,http.client.HTTPException): return None,None,None


def bearer(token):return ('Bearer '+token).encode()


def rejected(good,bad):
    return (([good+b'\x00suffix'],True),([good,bad+b'\x00suffix'],True),
            ([good+b'\x01suffix'],True),([bad,good],False),([b'',good],False))


def reject_pair(ports,method,path,fields,body,transport_invalid):
    a,b=[raw(port,method,path,fields,body) for port in ports]
    if transport_invalid:
        assert a[0] in (None,400) and b==UNAUTHORIZED,(method,path,a,b)
    else:
        assert a==b==UNAUTHORIZED,(method,path,a,b)


def native_read(root,ports,alias):
    v=completion.seed(root,'burn_in');e=v['e'];good=bearer(v['token']);bad=bearer(v['other'])
    spec=json.loads(f.sql(f"SELECT render_spec::text FROM vr2_render_executions WHERE id='{e}'"));spec['artifacts']=[dict(role='input',storage_key=v['key'],size_bytes=len(completion.DATA),sha256=hashlib.sha256(completion.DATA).hexdigest(),download_url='/artifact')]
    f.sql(f"UPDATE vr2_render_executions SET render_spec={f.literal(json.dumps(spec))}::jsonb WHERE id='{e}'")
    before=completion.snapshot(v); count=0
    for suffix in ('artifacts/input','output?fence_token='+report.FENCE,'cancel'):
        path=f'{alias}/executions/{e}/{suffix}'
        for fields,invalid in rejected(good,bad):
            reject_pair(ports,'GET',path,fields,None,invalid);count+=1
        for fields in ([good],[good,bad],[good,good]):
            a,b=[raw(port,'GET',path,fields) for port in ports]
            assert a[0]==b[0]==200,(suffix,a[:2],b[:2])
            if suffix=='artifacts/input': assert a[2]==b[2]==completion.DATA
            elif suffix=='cancel': assert a==b
            else:
                # Asset DTO timestamps/rendering may differ independently of
                # auth. Verify protected artifact identity and proof exactly.
                for key in ('id','task_id','storage_key','kind','sha256','size_bytes'):
                    assert a[2][key]==b[2][key],(key,a[2],b[2])
                assert a[2]['id']==v['asset']
            count+=1
        assert completion.snapshot(v)==before
    return count


def mutation_seed(root,action,legacy=False):
    if action=='complete':
        v=completion.seed(root,'noop')
        return v['e'],v['j'],v['token'],v['other'],lambda:completion.snapshot(v),lambda:completion.projection(v)['execution']=='completed',dict(fence_token=report.FENCE,output={})
    if action=='fail':
        e,j,token,other=failure.seed('paused')
        return e,j,token,other,lambda:failure.snapshot(e,j),lambda:not failure.semantic(e,j)['leased'],dict(fence_token=report.FENCE,error='fixture stop')
    e,j,token,other=report.seed(legacy)
    row=f.sql(f"SELECT worker_id FROM render_executions WHERE id='{e}'"); worker=row
    def snap():
        return f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_workers x WHERE id='{worker}'),(SELECT to_jsonb(x) FROM {'render_jobs' if legacy else 'vr2_jobs'} x WHERE id='{j}'))::text")
    def verify():
        if action=='heartbeat-worker': return f.sql(f"SELECT resources->>'probe' FROM render_workers WHERE id='{worker}'")=='1'
        if action=='logs': return f.sql(f"SELECT log_tail FROM render_executions WHERE id='{e}'").endswith('fixture log')
        if action=='claim': return True # available_slots=0 deliberately no claim mutation
        return f.sql(f"SELECT progress FROM render_executions WHERE id='{e}'")=='33'
    body={'heartbeat-worker':dict(status='busy',resources={'probe':1}), 'claim':dict(available_slots=0,accepted_transfer_modes=['http'],available_encoders=[]), 'logs':dict(fence_token=report.FENCE,text='fixture log'), 'heartbeat':report.BODY, 'progress':report.BODY}[action]
    target=worker if action in ('heartbeat-worker','claim') else e
    return target,j,token,other,snap,verify,body


def mutation_path(alias,action,ident):
    if action in ('heartbeat-worker','claim'): return f'{alias}/{ident}/'+('heartbeat' if action=='heartbeat-worker' else 'claim')
    return f'{alias}/executions/{ident}/{action}'


def mutation(root,ports,alias,action,legacy=False):
    ident,j,token,other,snapshot,_,body=mutation_seed(root,action,legacy)
    path=mutation_path(alias,action,ident);before=snapshot();count=0
    for fields,invalid in rejected(bearer(token),bearer(other)):
        reject_pair(ports,'POST',path,fields,body,invalid);count+=1
    assert snapshot()==before
    # Real valid first owner followed by a different valid worker credential
    # should still authorize the first, with independent fixture mutations.
    for port in ports:
        ident,j,token,other,snap,verify,body=mutation_seed(root,action,legacy)
        result=raw(port,'POST',mutation_path(alias,action,ident),[bearer(token),bearer(other)],body)
        assert result[0]==200 and verify(),(alias,action,legacy,result[:2])
    return count+1


def legacy_read(ports,alias):
    e,j,token,other=report.seed(True);good=bearer(token);bad=bearer(other)
    asset=f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) SELECT gen_random_uuid(),task_id,'video_final','legacy-fixture-{e}.bin',repeat('a',64),1 FROM render_jobs WHERE id='{j}' RETURNING id")
    f.sql(f"UPDATE render_executions SET output_json=jsonb_build_object('uploaded_output_asset_id','{asset}') WHERE id='{e}'")
    def snapshot():return f.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(x) FROM render_executions x WHERE id='{e}'),(SELECT to_jsonb(x) FROM render_jobs x WHERE id='{j}'))::text")
    before=snapshot();count=0
    for suffix in ('cancel','output?fence_token='+report.FENCE):
        path=f'{alias}/executions/{e}/{suffix}'
        for fields,invalid in rejected(good,bad):
            reject_pair(ports,'GET',path,fields,None,invalid);count+=1
        a,b=[raw(port,'GET',path,[good,bad]) for port in ports]
        assert a[0]==b[0]==200,(suffix,a[:2],b[:2])
        if suffix=='cancel': assert a==b
        else: assert a[2]['id']==b[2]['id']==asset and a[2]['storage_key']==b[2]['storage_key']
        count+=1
    assert snapshot()==before
    return count


def enroll(ports,alias):
    # Local enrollment uses a bootstrap bearer; regular enrollment remains
    # body-token only and is intentionally not changed by this patch.
    count=0; good=bearer(BOOTSTRAP);bad=bearer('wrong-bootstrap')
    key=str(uuid4()); body=dict(worker_key=key,name='Fixture',platform='linux')
    for fields,invalid in rejected(good,bad):
        reject_pair(ports,'POST',alias+'/local-enroll',fields,body,invalid);count+=1
    assert f.sql(f"SELECT count(*) FROM render_workers WHERE worker_key='{key}'")=='0'
    for port in ports:
        key=str(uuid4()); body=dict(worker_key=key,name='Fixture',platform='linux')
        result=raw(port,'POST',alias+'/local-enroll',[good,bad],body)
        assert result[0]==200 and f.sql(f"SELECT count(*) FROM render_workers WHERE worker_key='{key}' AND runtime_engine='python'")=='1',result[:2]
        # Native one-time invitation enrollment with absent bearer unchanged.
        key=str(uuid4());token=secrets.token_hex(32);eid=str(uuid4())
        f.sql(f"INSERT INTO vr2_render_enrollments(id,token_hash,label,expires_at) VALUES('{eid}','{hashlib.sha256(token.encode()).hexdigest()}','fixture',now()+interval '1 day')")
        result=raw(port,'POST',alias+'/enroll',[],dict(enrollment_token=token,worker_key=key,name='Fixture',platform='linux'))
        assert result[0]==200 and f.sql(f"SELECT count(*) FROM render_workers WHERE worker_key='{key}' AND runtime_engine='rust-v2'")=='1',result[:2]
    return count+2


def upload(root,ports,alias):
    # No actual media upload or ffprobe: only hold an incomplete multipart
    # request to observe preflight temporary files. For invalid auth, no
    # directory/file can be created. Valid auth must reach parsing; close
    # before completing any body and check no leftover temp or DB mutation.
    count=0
    for variant in ('nul','nul-second','other-first','valid-first'):
        for port in ports:
            e,j,token,other=report.seed(False);task=f.sql(f"SELECT task_id FROM render_executions WHERE id='{e}'");subtree=root/'v2'/'render'/task
            before=f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")
            good=bearer(token);bad=bearer(other)
            fields={'nul':[good+b'\x00junk'],'nul-second':[good,bad+b'\x00junk'],'other-first':[bad,good],'valid-first':[good,bad]}[variant]
            header=(f'POST {alias}/executions/{e}/output HTTP/1.1\r\nHost: localhost\r\nContent-Type: multipart/form-data; boundary=fixture\r\nContent-Length: 8192\r\nConnection: close\r\n'.encode()+b''.join(b'Authorization: '+x+b'\r\n' for x in fields)+b'\r\n--fixture\r\nContent-Disposition: form-data; name="file"; filename="fixture.bin"\r\nContent-Type: application/octet-stream\r\n\r\n'+b'x'*1024)
            sock=socket.create_connection(('127.0.0.1',port),timeout=8)
            try:
                sock.sendall(header)
                # Wait for the valid auth parser's temporary file, or the
                # full bounded observation interval on rejected auth.
                during=[]
                for _ in range(20):
                    time.sleep(.05)
                    during=[p for p in subtree.rglob('*') if p.is_file()] if subtree.exists() else []
                    if during:break
                if variant=='valid-first': assert during,(alias,variant,port)
                else: assert not during,(alias,variant,port,during)
            finally:sock.close()
            for _ in range(40):
                after=[p for p in subtree.rglob('*') if p.is_file()] if subtree.exists() else []
                if not after:break
                time.sleep(.05)
            assert not after and f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")==before,(alias,variant,port,after)
        count+=1
    return count


def obs_text(ports):
    count=0
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        # HeaderValue accepts opaque high bytes as HTTP field values, but
        # to_str() refuses them in the selected credential. Even a matching
        # legacy credential hash must not authenticate non-ASCII bytes.
        e,j,t,_=report.seed(True)
        worker=f.sql(f"SELECT worker_id FROM render_executions WHERE id='{e}'")
        bad=b'vrw_fixture_'+b'\x80'+b'opaque-credential'
        f.sql(f"UPDATE render_workers SET credential_hash='{hashlib.sha256(bad).hexdigest()}' WHERE id='{worker}'")
        before=f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")
        results=[raw(port,'GET',f'{alias}/executions/{e}/cancel',[b'Bearer '+bad]) for port in ports]
        assert results==[UNAUTHORIZED,UNAUTHORIZED],results
        assert f.sql(f"SELECT to_jsonb(x)::text FROM render_executions x WHERE id='{e}'")==before
        count+=1
        # A later opaque header value does not override the first ASCII
        # field; a valid mixed-case legacy scheme still matches original.
        e,j,t,_=report.seed(True)
        results=[raw(port,'GET',f'{alias}/executions/{e}/cancel',[b'bEaReR '+t.encode(),b'Bearer '+bad]) for port in ports]
        assert results[0]==results[1] and results[0][0]==200,results
        count+=1
        e,j,t,_=report.seed(False)
        results=[raw(port,'GET',f'{alias}/executions/{e}/cancel',[b'bearer '+t.encode()]) for port in ports]
        assert results==[UNAUTHORIZED,UNAUTHORIZED],results
        count+=1
    print(f'PASS {count} obs-text/scheme checks (selected legacy opaque credential denied, later opaque header ignored, native exact scheme)',flush=True)


def main():
    original=f.env_for
    f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL='true',ADMIN_BOOTSTRAP_SECRET=BOOTSTRAP)
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix='vr-worker-auth-header-') as d:
            root=Path(d);instances=[]
            try:
                for binary in (f.RUST,f.C):instances.append(f.start(binary,root,db))
                ports=[i[2] for i in instances]
                for alias in ('/render-workers/v1','/api/render-workers/v1'):
                    count=native_read(root,ports,alias)+legacy_read(ports,alias)
                    for action in ('complete','fail','heartbeat','progress','logs','heartbeat-worker','claim'):
                        count+=mutation(root,ports,alias,action)
                    count+=mutation(root,ports,alias,'progress',legacy=True)
                    count+=enroll(ports,alias)+upload(root,ports,alias)
                    print(f'PASS {alias} {count} raw bearer cases: reads, all worker mutation dispatch, legacy/boot, NUL/duplicate and partial upload cleanup',flush=True)
                obs_text(ports)
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        f.env_for=original


if __name__=='__main__':main()
