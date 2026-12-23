#!/usr/bin/env python3
"""Exact scoped worker complete/fail JSON MIME admission, no real media.

Use raw HTTP so an absent Content-Type remains absent. Disposable PG18,
actual Rust/C APIs and synthetic owned execution or noop completion. A
rejected request must never clear the lease or commit a receipt.
"""
import http.client
import json
from pathlib import Path
import subprocess
import socket
import sys
import tempfile
from uuid import uuid4
import worker_failure_fence_differential as failure
import worker_completion_receipt_differential as completion

f=failure.f
INVALID=(None,'text/plain','text/json','application/+json','application/json ; charset=utf-8',
         'application/json; charset=;','application/json; charset=""','application/json; charset =utf-8',
         'application/json; charset= utf-8','application/json; charset=utf-8 ; x=y',
         'application/json; charset="a\\\"b"','application/json;\tcharset=utf-8','application/json; x',
         'application/jsonx','application/json, text/plain')
VALID=('application/json','Application/JSON','application/vnd.test+json','application/json+foo',
       'application/a++json','application/json;', 'application/json; ','application/json; charset=UTF-8',
       'application/json; charset=','application/json; charset="utf-8"',
       'application/json; charset="utf-8" ; x=y','application/json;charset=utf-8;',
       'application/json; charset="utf-8";','application/json; x=y; z=q')
MISSING=(415,'text/plain; charset=utf-8',b'Expected request with `Content-Type: application/json`')


def raw(port,path,body,ctype,token=''):
    headers={}
    if ctype is not None: headers['Content-Type']=ctype
    if token: headers['Authorization']='Bearer '+token
    conn=http.client.HTTPConnection('127.0.0.1',port,timeout=10)
    try:
        conn.request('POST',path,body,headers)
        response=conn.getresponse()
        status=response.status; media=response.getheader('content-type'); payload=response.read()
        if media=='application/json': payload=json.loads(payload)
        return status,media,payload
    finally: conn.close()


def raw_fields(port,path,body,fields,token):
    # http.client.request cannot emit embedded NUL or repeated values as
    # independently controlled raw header fields.
    request=(f'POST {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nAuthorization: Bearer {token}\r\nContent-Length: {len(body)}\r\n'.encode()+
             b''.join(b'Content-Type: '+value+b'\r\n' for value in fields)+b'\r\n'+body)
    with socket.create_connection(('127.0.0.1',port),timeout=10) as sock:
        sock.sendall(request)
        try:
            response=http.client.HTTPResponse(sock);response.begin()
            status=response.status;media=response.getheader('content-type');value=response.read()
            return status,media,json.loads(value) if media=='application/json' else value
        except (OSError,http.client.HTTPException): return None,None,None


def run_header_wire(root,ports):
    count=0
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        for action in ('fail','complete'):
            def seeded():
                if action=='fail':
                    e,j,token,_=failure.seed('paused')
                    return e,token,lambda:failure.snapshot(e,j),lambda:failure.semantic(e,j)['leased'] is False
                v=completion.seed(root,'noop')
                def committed():
                    p=completion.projection(v)
                    return p['execution']=='completed' and p['receipt']==p['job_receipt']==completion.receipt(v)
                return v['e'],v['token'],lambda:completion.snapshot(v),committed
            e,token,snapshot,_=seeded();before=snapshot()
            body=json.dumps({'fence_token':failure.report.FENCE,**({'error':'fixture stop'} if action=='fail' else {'output':{}})}).encode()
            path=f'{alias}/executions/{e}/{action}'
            for fields in ((b'application/json\x00junk',),(b'application/json; charset=utf-8\x00junk',),
                           (b'application/json',b'text/plain\x00junk'),(b'application/json\x00junk',b'application/json')):
                a,b=[raw_fields(port,path,body,fields,token) for port in ports]
                # Hyper rejects NUL at transport (400); LWS exposes NUL in
                # its copied bytes, so the scoped admission returns 415.
                assert a[0] in (None,400) and b==MISSING and snapshot()==before,(alias,action,fields,a,b)
                count+=1
            for fields in ((b'text/plain',b'application/json'),(b'',b'application/json'),
                           (b'application/json; x',b'application/json')):
                results=[raw_fields(port,path,body,fields,token) for port in ports]
                assert results==[MISSING,MISSING] and snapshot()==before,(alias,action,fields,results)
                count+=1
            for fields in ((b'application/json',b'text/plain'),(b'application/json',b'application/json; x'),
                           (b'application/json',b''),(b'application/json',b'application/json')):
                for port in ports:
                    e2,token2,_,committed=seeded()
                    result=raw_fields(port,f'{alias}/executions/{e2}/{action}',body,fields,token2)
                    assert result[0]==200 and committed(),(alias,action,fields,result)
                count+=1
    print(f'PASS {count} raw repeated/NUL Content-Type cases; valid owner NUL never mutates, exact first-header duplicate precedence',flush=True)


def run(root,ports):
    count=0
    for alias in ('/render-workers/v1','/api/render-workers/v1'):
        for action in ('fail','complete'):
            if action=='fail':
                e,j,token,other=failure.seed('paused')
                body={'fence_token':failure.report.FENCE,'error':'fixture stop'}
                def snapshot(): return failure.snapshot(e,j)
            else:
                v=completion.seed(root,'noop'); e=v['e']; token=v['token']; other=v['other']
                body={'fence_token':failure.report.FENCE,'output':{}}
                def snapshot(): return completion.snapshot(v)
            before=snapshot()
            payload=json.dumps(body).encode()
            # Valid owner and semantically valid body would otherwise perform
            # a real write. Malformed/missing JSON and absent auth must also
            # lose to the original MIME extractor.
            path=f'{alias}/executions/{e}/'+action
            for ctype in INVALID:
                for credential,data in ((token,payload),('',b'{'),(other,payload)):
                    results=[raw(port,path,data,ctype,credential) for port in ports]
                    assert results==[MISSING,MISSING],(alias,action,ctype,results)
                    count+=1
            assert snapshot()==before
            # Valid MIME passes through to native authorization, regardless
            # of subtype/parameter spelling. Use a non-existent execution.
            for ctype in VALID:
                results=[raw(port,f'{alias}/executions/{uuid4()}/'+action,payload,ctype) for port in ports]
                assert results[0]==results[1] and results[0][0]==401,(alias,action,ctype,results)
                count+=1
            # Path<Uuid> precedes MIME; no body or auth required.
            results=[raw(port,f'{alias}/executions/bad/'+action,b'{','text/plain') for port in ports]
            assert results[0]==results[1] and results[0][:2]==(400,'text/plain; charset=utf-8'),results
            count+=1
            assert snapshot()==before
            # Real owner/vendor +json with valid body remains admitted, with
            # exact stored semantic result per separately seeded API.
            for port in ports:
                if action=='fail':
                    e2,j2,t2,_=failure.seed('paused')
                    result=raw(port,f'{alias}/executions/{e2}/fail',payload,'application/vnd.test+json; charset=utf-8',t2)
                    assert result[0]==200 and result[2]['state']=='paused' and not failure.semantic(e2,j2)['leased'],result
                else:
                    v2=completion.seed(root,'noop')
                    result=raw(port,f'{alias}/executions/{v2["e"]}/complete',payload,'application/vnd.test+json; charset=utf-8',v2['token'])
                    p=completion.projection(v2)
                    assert result[0]==200 and p['execution']=='completed' and p['receipt']==p['job_receipt']==completion.receipt(v2),result
            count+=1
    print(f'PASS {count} paired raw MIME checks: exact 415/401/Path error ordering, valid vendor JSON writes and no denied execution/receipt mutation',flush=True)


def main():
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix='vr-worker-mime-') as d:
            root=Path(d); instances=[]
            try:
                for binary in (f.RUST,f.C):instances.append(f.start(binary,root,db))
                ports=[i[2] for i in instances]
                if sys.argv[1:]==['--header-wire']: run_header_wire(root,ports)
                else: run(root,ports)
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=='__main__':main()
