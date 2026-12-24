#!/usr/bin/env python3
"""Actual original Rust/C named Bilibili account GET; synthetic private PG only."""
import argparse,json,pathlib,subprocess,tempfile,time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as f
import bilibili_settings_differential as b
from bilibili_p2_admission_differential import init

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture-netns',action='store_true',required=True);parser.parse_args()
    assert len(f.sh('ip','-o','link','show').splitlines())==1 and not f.sh('ip','route','show')
    instances=[]
    with tempfile.TemporaryDirectory(prefix='vr-bili-accounts-read-') as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root)
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service))
            def pair(path='/bilibili/accounts',token=f.TOKEN,service=False):
                i=2 if service else 0
                out=[b.req(instances[j][2],path=path,token=token,service=service) for j in (i,i+1)]
                assert out[0]==out[1],out;return out[0]
            def snapshot():return f.sql('SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),\'[]\'::jsonb)::text FROM accounts a')
            assert pair()==(200,{'accounts':[]})
            assert pair(token=None)[0]==401 and pair(token='wrong')[0]==401
            assert pair(token=b.HMAC,service=True)==(404,{'detail':'Not Found'})
            ids=[str(uuid4()) for _ in range(4)]
            f.sql(f"""INSERT INTO accounts(id,platform,name,is_active,check_state,secrets_encrypted,last_checked_at,rotated_at,last_check_message) VALUES
              ('{ids[0]}','bilibili','zeta',false,'invalid','','2026-01-01T00:00:00.001Z',NULL,'synthetic hidden message'),
              ('{ids[1]}','bilibili','Alpha',true,'valid','synthetic hidden credential','2026-01-01T00:00:00.123456Z','2026-01-01T00:00:00Z','synthetic hidden message'),
              ('{ids[2]}','bilibili','科技',true,'unchecked',' ',NULL,'2026-01-01T00:00:00.999Z',NULL),
              ('{ids[3]}','douyin','other',true,'valid','synthetic hidden credential',NULL,NULL,NULL)""")
            before=snapshot();result=pair();assert result[0]==200
            rows=result[1]['accounts'];assert [r['id'] for r in rows]==[ids[1],ids[0],ids[2]]
            assert all(set(r)=={'id','name','is_active','check_state','cookie_set','rotated_at','last_checked_at'} for r in rows)
            assert [r['cookie_set'] for r in rows]==[True,False,True] and rows[1]['is_active'] is False
            assert 'synthetic hidden' not in json.dumps(result) and pair('/bilibili/accounts?platform=douyin')==result
            assert pair(token=None)[0]==401 and pair(token=b.HMAC,service=True)[0]==404 and before==snapshot()
            # Wrong platform's malformed optional timestamps must not affect this list.
            f.sql(f"UPDATE accounts SET rotated_at='infinity'::timestamptz WHERE id='{ids[3]}'")
            before=snapshot();assert pair()==result and before==snapshot()
            # Rust SQLx/Chrono may panic on infinity. Assert only C safe refusal.
            cp=instances[1][2]
            for field in ('rotated_at','last_checked_at'):
                f.sql(f"UPDATE accounts SET {field}='infinity'::timestamptz WHERE id='{ids[0]}'")
                before=snapshot();assert b.req(cp,path='/bilibili/accounts',token=f.TOKEN)[0]==500 and before==snapshot()
                f.sql(f"UPDATE accounts SET {field}='10000-01-01 UTC'::timestamptz WHERE id='{ids[0]}'")
                before=snapshot();assert b.req(instances[0][2],path='/bilibili/accounts',token=f.TOKEN)[0]==200
                assert b.req(cp,path='/bilibili/accounts',token=f.TOKEN)[0]==503 and before==snapshot()
                f.sql(f"UPDATE accounts SET {field}=NULL WHERE id='{ids[0]}'")
            # Two deferred reads hold private SQL locks without blocking HTTP health.
            before=snapshot();lock=subprocess.Popen(['docker','exec',f.CONTAINER,'psql','-U','postgres','-Atq','-v','ON_ERROR_STOP=1','-c',"SET application_name='bili_accounts_fixture_lock';BEGIN;LOCK TABLE accounts IN ACCESS EXCLUSIVE MODE;SELECT pg_sleep(5);COMMIT;"],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            try:
                for _ in range(50):
                    if f.sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='bili_accounts_fixture_lock' AND wait_event='PgSleep'")=="1":break
                    time.sleep(.05)
                else:raise RuntimeError('fixture lock unavailable')
                with ThreadPoolExecutor(max_workers=2) as pool:
                    pending=[pool.submit(b.req,cp,path='/bilibili/accounts',token=f.TOKEN) for _ in range(2)]
                    for _ in range(40):
                        if int(f.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE '%WITH selected AS MATERIALIZED%'"))>=2:break
                        time.sleep(.05)
                    else:raise RuntimeError('two fixture read locks unavailable')
                    start=time.monotonic();assert b.req(cp,path='/health')[0]==200 and time.monotonic()-start<1.5
                    assert b.req(cp,path='/bilibili/accounts',token=f.TOKEN)[0]==503
                    assert [p.result()[0] for p in pending]==[500,500]
            finally:assert lock.wait(timeout=9)==0
            assert pair()[0]==200 and before==snapshot()
            print('PASS named Bilibili account GET actual Rust/C: public DTO, filter/order, boolean credential presence only, auth/service separation, holds, bounded concurrent SQL, unchanged DB',flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
            if f.created:subprocess.run(['docker','rm','-f','-v',f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=='__main__':main()
