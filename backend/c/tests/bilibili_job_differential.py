"""Original Bilibili job receipt GET: isolated Rust/C DB and async parity."""
import argparse,pathlib,socket,subprocess,tempfile,time,uuid
from concurrent.futures import ThreadPoolExecutor
import bilibili_settings_differential as b
import source_recovery_differential as f
from bilibili_p2_admission_differential import init

def snapshot():
    return f.sql("SELECT jsonb_build_object('tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j))::text")

def locks():
    return int(f.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query ILIKE '%publish_jobs%'"))

def wait_locks(n):
    until=time.monotonic()+2
    while time.monotonic()<until:
        if locks()==n:return
        time.sleep(.02)
    raise AssertionError(('receipt fixture locks',n,locks()))

def concurrency(ports,service,path,token,expected):
    # Original async Rust read and C read should remain independently pending;
    # both HTTP health routes must respond while the disposable table is locked.
    before=snapshot()
    lock=subprocess.Popen(['docker','exec','-i',f.CONTAINER,'psql','-U','postgres','-Atq','-v','ON_ERROR_STOP=1'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    pool=ThreadPoolExecutor(max_workers=2);cancelled=None;released=False
    try:
        lock.stdin.write("BEGIN; LOCK TABLE publish_jobs IN ACCESS EXCLUSIVE MODE; SELECT 'held';\n");lock.stdin.flush()
        assert lock.stdout.readline().strip()=='held'
        pend=[pool.submit(b.req,p,path=path,token=token,service=service) for p in ports]
        wait_locks(2);assert not any(p.done() for p in pend)
        for p in ports:
            t=time.monotonic();assert b.req(p,path='/health',service=service)[0]==200 and time.monotonic()-t<1.5
        # One more C read occupies its second worker slot. The third receives
        # 503, even with both C workers blocked. Then disconnect a reader.
        cancelled=socket.create_connection(('127.0.0.1',ports[1]),timeout=2)
        raw_path=path if service else '/api/v1'+path
        key='x-videoroll-internal-token' if service else 'x-videoroll-v2-internal-token'
        cancelled.sendall(f'GET {raw_path} HTTP/1.1\r\nHost: 127.0.0.1:{ports[1]}\r\n{key}: {token}\r\nConnection: close\r\n\r\n'.encode())
        wait_locks(3)
        assert b.req(ports[1],path=path,token=token,service=service)[0]==503
        cancelled.close();cancelled=None
        assert pend[1].result(timeout=6)==(500,{'detail':'internal server error'})
        wait_locks(1);assert not pend[0].done()
        lock.stdin.write('ROLLBACK;\n');lock.stdin.flush();released=True
        assert pend[0].result(timeout=6)==expected
        assert b.req(ports[1],path=path,token=token,service=service)==expected
        assert before==snapshot()
    finally:
        if cancelled is not None:cancelled.close()
        if not released:
            lock.stdin.write('ROLLBACK;\n');lock.stdin.flush()
        pool.shutdown(wait=True)
        lock.stdin.close();assert lock.wait(timeout=6)==0

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture-netns',action='store_true');args=parser.parse_args()
    if args.fixture_netns:assert len(f.sh('ip','-o','link','show').splitlines())==1 and not f.sh('ip','route','show')
    with tempfile.TemporaryDirectory(prefix='vr-bili-job-') as tmp:
        root=pathlib.Path(tmp);instances=[]
        try:
            db=init(root) if args.fixture_netns else f.initialize()
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service))
            task=str(uuid.uuid4());ids=[uuid.uuid4() for _ in range(3)]
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','youtube','authorized','created','rust')")
            for job,platform,aid,bvid,created,updated in [
                (ids[0],'bilibili',"'123'","'BV1TEST'",'2026-12-23 13:21:45+08','2026-12-23 13:21:46.123+08'),
                (ids[1],'bilibili','NULL','NULL','2026-12-23 13:21:45.001234+08','2026-12-23 13:21:46.000001+08'),
                (ids[2],'douyin','NULL',"'fixture-external'",'2026-12-23 13:21:45.100+08','2026-12-23 13:21:46.12345+08')]:
                f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,aid,meta_json,created_at,updated_at) VALUES('{job}','{task}','{platform}','draft',{bvid},{aid},'{{}}'::jsonb,'{created}','{updated}')")
            for service in (False,True):
                ports=[p[2] for p in instances[(2 if service else 0):(4 if service else 2)]]
                token=b.HMAC if service else f.TOKEN
                base='/bilibili/publish/jobs/'
                before=snapshot()
                for raw in [str(x) for x in ids]+[ids[0].hex,ids[0].urn,str(ids[0]).upper(),'%7B'+str(ids[0])+'%7D',str(uuid.uuid4()),'not-a-uuid',str(ids[0])+'%3Fsuffix']:
                    a,c=[b.req(p,path=base+raw,token=token,service=service) for p in ports]
                    assert a==c,(raw,a,c)
                    if a[0]==200:assert set(a[1])=={'id','task_id','state','aid','bvid','created_at','updated_at'}
                for bad in (None,'bad'):
                    a,c=[b.req(p,path=base+str(ids[0]),token=bad,service=service) for p in ports]
                    assert a==c and a[0] in (401,403),(a,c)
                assert before==snapshot()
                for field in ('created_at','updated_at'):
                    f.sql(f"UPDATE publish_jobs SET {field}='infinity'::timestamptz WHERE id='{ids[1]}'")
                    before=snapshot();assert b.req(ports[1],path=base+str(ids[1]),token=token,service=service)[0]==500 and before==snapshot()
                    f.sql(f"UPDATE publish_jobs SET {field}='10000-01-01 UTC'::timestamptz WHERE id='{ids[1]}'")
                    before=snapshot();assert b.req(ports[0],path=base+str(ids[1]),token=token,service=service)[0]==200
                    assert b.req(ports[1],path=base+str(ids[1]),token=token,service=service)[0]==503 and before==snapshot()
                    f.sql(f"UPDATE publish_jobs SET {field}='2026-01-01 UTC'::timestamptz WHERE id='{ids[1]}'")
                path=base+str(ids[0]);expected=b.req(ports[0],path=path,token=token,service=service)
                assert expected[0]==200
                concurrency(ports,service,path,token,expected)
                assert f.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}' AND state='draft'")=='3'
                print('PASS Bilibili receipt exact DTO/UUID/auth, timestamp holds, bounded deferred lock/health/cancel/recovery',service,flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
if __name__=='__main__':
    try:main()
    finally:
        if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
