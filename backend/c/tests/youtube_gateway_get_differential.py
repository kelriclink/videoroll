#!/usr/bin/env python3
"""Browser GET wildcard refusal and standalone YouTube HMAC boundary.

Actual paired Rust/C API + standalone youtube-ingest roles, isolated PG18,
synthetic source rows, no network/platform/yt-dlp. Direct LWS raw alias
mismatches are a known cutover blocker, not accepted contract parity.
"""
import hashlib
import hmac
import http.client
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
from uuid import uuid4
import source_recovery_differential as f

SECRET='isolated-youtube-gateway-service-secret'
HMAC='v1.'+hmac.new(SECRET.encode(),b'videoroll-internal-service:v1',hashlib.sha256).hexdigest()
BROWSER={'x-videoroll-v2-internal-token':f.TOKEN}
INTERNAL={'x-videoroll-internal-token':HMAC}
DENIED=(404,'application/json',{'detail':'youtube browser operation not found'})
NOT_FOUND=(404,'application/json',{'detail':'Not Found'})
UNAUTHORIZED=(401,'application/json',{'detail':'not authorized'})


def request(port,path,headers=None,method='GET'):
    conn=http.client.HTTPConnection('127.0.0.1',port,timeout=10)
    try:
        conn.request(method,path,headers=headers or {})
        r=conn.getresponse();data=r.read();media=r.getheader('content-type')
        return r.status,media,json.loads(data) if media=='application/json' and method!='HEAD' else data
    finally:conn.close()


def start(binary,root,db,service):
    with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f'127.0.0.1:{port}',INTERNAL_API_SECRET=SECRET)
    log=(root/f'{binary.name}-{service}.log').open('wb')
    proc=subprocess.Popen([str(binary)]+(['service','youtube-ingest'] if service else ['api']),env=env,stdout=log,stderr=log)
    for _ in range(120):
        if proc.poll() is not None:
            log.close();raise RuntimeError((root/f'{binary.name}-{service}.log').read_text()[-1500:])
        try:
            if request(port,'/health')[0]==200:return proc,log,port
        except OSError:pass
        time.sleep(.1)
    f.stop((proc,log,port));raise RuntimeError('isolated role startup timeout')


def seed():
    ids=[str(uuid4()) for _ in range(3)]
    f.sql(f"""INSERT INTO youtube_sources(id,source_type,source_id,source_url,display_name,license,proof_url,enabled,auto_process,scan_interval_minutes,scan_limit,
      scan_lock_owner,scan_lock_until,last_scan_started_at,last_scan_finished_at,last_nonempty_scan_finished_at,
      last_scan_discovered_count,last_scan_created_count,last_scan_started_pipeline_count,last_scan_skipped_duplicates,last_scan_error,last_nonempty_discovered_count,
      total_scan_count,total_failed_scan_count,total_created_count,total_started_pipeline_count,created_at,updated_at) VALUES
      ('{ids[0]}','channel','UC12345678901234567890','  ','Fixture channel','own',NULL,true,true,60,20,'fixture','2099-01-01','2025-01-01T01:02:03Z',NULL,'2025-01-01T08:02:04.123456+08:00',5,3,2,1,NULL,5,12,2,3,2,'2025-01-02T03:04:05.123456+08:00','2025-01-02T03:04:05.123Z'),
      ('{ids[1]}','playlist','PL12345678901234567890',NULL,NULL,'cc','https://example.invalid/license',false,false,120,9,'fixture','2000-01-01','2025-01-01T01:02:03.120000Z','2025-01-01T01:03:03.000001Z',NULL,0,0,0,0,'fixture error',0,3,1,0,0,'2025-01-03T01:02:03Z','2025-01-03T01:02:03.100000Z'),
      ('{ids[2]}','channel','UC22222222222222222222','https://example.invalid/fixture','Fixture exact URL','authorized',NULL,true,false,45,2,NULL,NULL,NULL,NULL,NULL,0,0,0,0,NULL,0,0,0,0,0,'2024-12-31T23:59:59-05:00','2025-01-01T10:00:01.123400+05:00');""")
    return ids


def snapshot():
    return f.sql("SELECT jsonb_build_array((SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM youtube_sources s),(SELECT count(*) FROM tasks),(SELECT count(*) FROM ingested_videos))::text")


def run(api,service,ids):
    before=snapshot(); count=0
    def exact(ports,path,headers,expected):
        nonlocal count
        a,b=[request(p,path,headers) for p in ports]
        assert a==b==expected,(path,a,b,expected)
        count+=1
    for ports,path,auth in ((api,'/api/v1/youtube/sources',BROWSER),(api,'/api/v1/youtube/sources',{'Authorization':'Bearer '+f.TOKEN}),(service,'/youtube/sources',INTERNAL)):
        for suffix in ('','?limit=1','?ignored=%2F..%2F%3F&limit=-1'):
            a,b=[request(p,path+suffix,auth) for p in ports]
            assert a==b and a[:2]==(200,'application/json'),(path,a,b)
            assert [r['id'] for r in a[2]]==[ids[1],ids[0],ids[2]]
            assert [r['scan_running'] for r in a[2]]==[False,True,False]
            assert a[2][0]['source_url']=='https://www.youtube.com/playlist?list=PL12345678901234567890' and a[2][1]['source_url']=='https://www.youtube.com/channel/UC12345678901234567890' and a[2][2]['source_url']=='https://example.invalid/fixture'
            count+=1
    # Browser wildcard denies per-id and all unsupported GET operations;
    # exact concrete sources route is selected separately, never a remote
    # URL or internal HMAC delegation.
    denied=('/youtube/sources/'+ids[0],'/youtube/sources/','/youtube/scan','/youtube/ingest','/youtube/sources/'+ids[0]+'/scan','/youtube/sources/'+ids[0]+'/scan/start','/youtube/unknown','/youtube/sources%3Fjunk','/youtube/sources%23junk','/youtube/sources%25','/youtube/%FF','/youtube/https:%2F%2Fexample.invalid')
    for path in denied:
        exact(api,'/api/v1'+path,BROWSER,DENIED)
        exact(api,'/api/v1'+path,{},UNAUTHORIZED)
    for auth in ({},INTERNAL,{'Authorization':'Bearer '+HMAC},{'x-videoroll-v2-internal-token':'wrong'}):
        exact(api,'/api/v1/youtube/sources',auth,UNAUTHORIZED)
    for auth,expected in (({},(401,'application/json',{'detail':'internal service credentials required'})),(BROWSER,(401,'application/json',{'detail':'internal service credentials required'})),({'x-videoroll-internal-token':'wrong'},(403,'application/json',{'detail':'invalid internal service credentials'}))):
        exact(service,'/youtube/sources',auth,expected)
    for path in ('/youtube/sources/'+ids[0],'/youtube/unknown','/youtube/scan','/youtube/ingest','/subtitle/settings','/bilibili/auth/me'):
        exact(service,path,INTERNAL,NOT_FOUND)
    for port in service:
        assert request(port,'/health')==(200,'application/json',{'status':'ok'})
        assert request(port,'/health',method='HEAD')==(404,'application/json',b'')
        assert request(port,'/health',method='POST')==NOT_FOUND
        assert request(port,'/youtube/sources/'+ids[0],INTERNAL,'HEAD')==(404,'application/json',b'')
    assert snapshot()==before
    print(f'PASS {count} browser/standalone GET list semantics, normal wildcard refusal and auth/HMAC isolation cases; read-only rows unchanged',flush=True)
    blockers=[]
    # Direct LWS parser already loses raw literal/encoded segment distinction.
    # Report these, never assert that a C 200 response is the desired contract.
    for ports,prefix,auth in ((api,'/api/v1',BROWSER),(service,'',INTERNAL)):
        for path in ('/youtube/%73ources','/youtube/sources%2F..%2Fsources','/youtube/./sources','/youtube//sources'):
            a,b=[request(p,prefix+path,auth) for p in ports]
            assert a[0]==404,(prefix,path,a)
            if a!=b: blockers.append((prefix+path,a[0],b[0]))
    assert snapshot()==before
    print('RAW PATH BLOCKERS (Rust status, C status):',blockers,flush=True)
    if '--require-raw-path-fidelity' in sys.argv and blockers:
        raise AssertionError('raw path admission is still not qualified')
    print('Canonical list SourceRead timestamps, nullable precision and original UTC order match exactly.',flush=True)
    # Remove only isolated seeded rows, then qualify empty-list projection.
    f.sql("DELETE FROM youtube_sources WHERE id IN ("+','.join(f.literal(value)+'::uuid' for value in ids)+")")
    empty=snapshot()
    exact(api,'/api/v1/youtube/sources',BROWSER,(200,'application/json',[]))
    exact(service,'/youtube/sources',INTERNAL,(200,'application/json',[]))
    assert snapshot()==empty
    print('PASS empty browser/internal source list exact and unchanged',flush=True)


def main():
    try:
        db=f.initialize();ids=seed()
        with tempfile.TemporaryDirectory(prefix='vr-youtube-gateway-') as d:
            root=Path(d);instances=[]
            try:
                for service in (False,True):
                    for binary in (f.RUST,f.C):instances.append(start(binary,root,db,service))
                run([i[2] for i in instances[:2]],[i[2] for i in instances[2:]],ids)
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=='__main__':main()
