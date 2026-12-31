#!/usr/bin/env python3
"""Real maintenance CLI and resident, private PG18, no publisher or network."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_reboot_startup import invoke, resident, wait_for


def seed(db, *, batch=False, alter=""):
    task, flow, stage, receipt, group = (str(uuid4()) for _ in range(5))
    binding = f"'{group}'" if batch else "NULL"
    batch_sql = f"""
        INSERT INTO publish_batches(id,task_id,expected_targets,request_json)
          VALUES ('{group}','{task}','[{{"platform":"bilibili","account_id":null,"key":"bilibili:default"}}]',
                  '{{"platforms":["bilibili"]}}');
        UPDATE tasks SET active_publish_batch_id='{group}' WHERE id='{task}';
    """ if batch else ""
    db.sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
          VALUES ('{task}','local','own','publishing','rust',100);
        {batch_sql}
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          VALUES ('{flow}','{task}',2,'running','publish',
                  '{{"bilibili_direct_v1":{{"publish_job_id":"{receipt}"}},"auto_publish_platforms":["bilibili"]}}');
        INSERT INTO operation_inbox(id,operation_key,status,workflow_id,task_id,stage,generation,
                                    attempt_count,max_attempts,lease_owner,lease_token,lease_until,runtime_engine)
          VALUES ('{stage}','vr2:{flow}:publish:2','running','{flow}','{task}','publish',2,
                  1,1,'c-bilibili-v1',gen_random_uuid(),now()-interval '1 minute','rust-v2');
        INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,operation_key,lease_owner,lease_until,
                                 started_at,upload_active,upload_progress,response_json)
          VALUES ('{receipt}','{task}',{binding},'bilibili','submitting','publish-job:{receipt}',
                  'rust-v2',now()+interval '40 hours',now()-interval '5 hours',true,77,'{{"evidence":"upload"}}');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_owner,lease_until,result_json)
          VALUES (gen_random_uuid(),'publish-job:{receipt}','python','processing','rust-v2',
                  now()+interval '40 hours','{{"evidence":"reservation"}}');
        {alter.format(task=task, flow=flow, stage=stage, receipt=receipt, group=group)}
    """)
    return stage


def snapshot(db):
    return json.loads(db.sql("""SELECT jsonb_object_agg(j.id,jsonb_build_object(
        'job',j,'task',t,'flow',w,'receipt',p,'inbox',i,'batch',b,
        'events',(SELECT jsonb_agg(e.kind ORDER BY e.id) FROM workflow_events e WHERE e.job_id=j.id),
        'outbox',(SELECT jsonb_agg(o.operation_key) FROM outbox_events o WHERE o.aggregate_id=b.id::text)))
        FROM operation_inbox j JOIN tasks t ON t.id=j.task_id JOIN vr2_workflows w ON w.id=j.workflow_id
        JOIN publish_jobs p ON p.task_id=t.id JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text
        LEFT JOIN publish_batches b ON b.id=p.batch_id WHERE j.stage='publish'"""))


def assert_unknown(before, after):
    j, p, i, b = (after[key] for key in ('job', 'receipt', 'inbox', 'batch'))
    assert j['status'] == after['flow']['state'] == p['state'] == 'unknown', after
    assert j['attempt_count'] == j['max_attempts'] == 1 and j['lease_token'] is None
    assert j['available_at'] == before['job']['available_at'] and j['operation_key'] == before['job']['operation_key']
    assert after['task']['status'] == 'failed' and after['task']['error_code'] == 'PUBLISH_OUTCOME_UNKNOWN'
    assert after['events'] == ['publish.unknown'] and i['status'] == 'completed'
    assert all(x['lease_owner'] is None and x['lease_until'] is None for x in (j, p, i))
    assert not p['upload_active'] and p['upload_progress'] == 77 and p['started_at'] == before['receipt']['started_at']
    assert p['response_json']['previous_response'] == before['receipt']['response_json']
    assert i['result_json']['previous_result'] == before['inbox']['result_json']
    for result in (p['response_json'], i['result_json']):
        assert result['confirmed'] is False and result['verify_platform_before_retry'] is True
    if b:
        assert b['state'] == 'failed' and b['finished_at'] and b['cleanup_enqueued_at'] is None
        assert after['outbox'] == [f"workflow-publish-finished:{b['id']}:failed"]
    else:
        assert after['outbox'] is None


def exercise(db, binary):
    assert int(db.sql('SHOW server_version_num')) // 10000 == 18
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root))

    def tick():
        result = invoke(binary, 'worker-maintenance-tick', env)
        assert result.returncode == 0, result
        counts = dict(line.rsplit(': ', 1) for line in result.stdout.splitlines())
        return int(counts['expired publish quarantine']), result.stderr

    awaiting = "UPDATE operation_inbox SET status='awaiting',lease_token=NULL,lease_until=NULL,"
    stale = awaiting + "updated_at=now()-interval '49 hours' WHERE id='{stage}';"
    changed = [seed(db), seed(db, batch=True), seed(db, alter=stale)]
    protected = [seed(db, alter=sql) for sql in (
        "UPDATE operation_inbox SET lease_until=now()+interval '1 hour' WHERE id='{stage}';",
        "UPDATE operation_inbox SET lease_owner='another-executor' WHERE id='{stage}';",
        "UPDATE operation_inbox SET operation_key='foreign:{stage}' WHERE id='{stage}';",
        "UPDATE operation_inbox SET generation=1,operation_key='vr2:{flow}:publish:1' WHERE id='{stage}';",
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{task}',3,'running','publish');",
        "UPDATE tasks SET runtime_owner='python' WHERE id='{task}';",
        "UPDATE vr2_workflows SET state='paused' WHERE id='{flow}';",
        "UPDATE operation_inbox SET status='unknown' WHERE id='{stage}';",
        awaiting + "updated_at=now() WHERE id='{stage}';",
        stale + "UPDATE operation_inbox SET external_ticket='native-batch:{group}' WHERE id='{stage}';",
        "UPDATE publish_jobs SET operation_key='other:{receipt}' WHERE id='{receipt}';",
        "UPDATE publish_jobs SET account_id=gen_random_uuid() WHERE id='{receipt}';",
        "UPDATE publish_jobs SET state='published',bvid='BV-preserved' WHERE id='{receipt}';",
        "UPDATE operation_inbox SET lease_owner='python' WHERE operation_key='publish-job:{receipt}';",
    )]
    protected.append(seed(db, batch=True, alter="UPDATE publish_batches SET request_json='{{}}' WHERE id='{group}';"))
    before = snapshot(db)
    n, log = tick()
    assert n == len(changed) and 'publish quarantine deferred: 5;' in log, (n, log)
    after = snapshot(db)
    for stage in changed:
        assert_unknown(before[stage], after[stage])
    for stage in protected:
        assert after[stage] == before[stage], stage
    assert tick()[0] == 0 and snapshot(db) == after
    print('PASS PG18 production tick: direct, batch, 49h awaiting, owner/key/generation/receipt fences, idempotent', flush=True)

    # Change later candidates after discovery, before their individual locks.
    first = seed(db, alter="UPDATE operation_inbox SET updated_at='2000-01-01' WHERE id='{stage}';")
    renewed, replaced = seed(db), seed(db)
    db.sql(f"""CREATE FUNCTION change_lease() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
        UPDATE operation_inbox SET lease_until=now()+interval '1 hour' WHERE id='{renewed}';
        UPDATE operation_inbox SET lease_token=gen_random_uuid() WHERE id='{replaced}';
        RETURN NEW; END $$;
        CREATE TRIGGER change_lease AFTER INSERT ON workflow_events FOR EACH ROW
          WHEN (NEW.job_id='{first}') EXECUTE FUNCTION change_lease()""")
    before = snapshot(db)
    assert tick()[0] == 1
    after = snapshot(db)
    assert_unknown(before[first], after[first])
    for stage, field in ((renewed, 'lease_until'), (replaced, 'lease_token')):
        assert after[stage]['job'][field] != before[stage]['job'][field]
        before[stage]['job'][field] = after[stage]['job'][field]
        assert after[stage] == before[stage]
    db.sql('DROP TRIGGER change_lease ON workflow_events; DROP FUNCTION change_lease()')
    assert tick()[0] == 1
    assert_unknown(after[replaced], snapshot(db)[replaced])
    print('PASS locked recheck skips renewed and replaced leases from a stale scan', flush=True)

    # A final audit failure must roll back even the original receipt and batch outbox.
    stage = seed(db, batch=True)
    db.sql(f"""CREATE FUNCTION reject_audit() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN RAISE EXCEPTION 'fixture audit failure'; END $$;
      CREATE TRIGGER reject_audit BEFORE INSERT ON workflow_events FOR EACH ROW
        WHEN (NEW.job_id='{stage}') EXECUTE FUNCTION reject_audit()""")
    before = snapshot(db)
    failed = invoke(binary, 'worker-maintenance-tick', env)
    assert failed.returncode == 1 and 'expired publish quarantine:' in failed.stderr, failed
    assert 'translation trace reap: 0' in failed.stdout and snapshot(db) == before
    db.sql('DROP TRIGGER reject_audit ON workflow_events; DROP FUNCTION reject_audit()')
    with ThreadPoolExecutor(max_workers=4) as pool:
        assert sum(pool.map(lambda _: tick()[0], range(4))) == 1
    assert_unknown(before[stage], snapshot(db)[stage])
    print('PASS atomic audit rollback, later maintenance still runs, four concurrent ticks settle exactly once', flush=True)

    # More than a full page of older bad bindings must not starve a new C claim.
    db.sql("""WITH fixture AS (SELECT gen_random_uuid() task,gen_random_uuid() flow FROM generate_series(1,101)),
        tasks_created AS (INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
          SELECT task,'local','own','publishing','rust',100 FROM fixture),
        flows AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          SELECT flow,task,1,'running','publish','{"bilibili_direct_v1":{"publish_job_id":"bad"}}' FROM fixture)
        INSERT INTO operation_inbox(id,operation_key,status,workflow_id,task_id,stage,generation,attempt_count,
                                    max_attempts,lease_owner,lease_token,lease_until,runtime_engine,updated_at)
          SELECT gen_random_uuid(),'vr2:'||flow||':publish:1','running',flow,task,'publish',1,1,1,
                 'c-bilibili-v1',gen_random_uuid(),'2001-01-01','rust-v2','2001-01-01' FROM fixture""")
    stage = seed(db)
    before = snapshot(db)
    log = db.root / 'resident.log'
    with resident(binary, 'worker-maintenance', env, log) as proc:
        wait_for(proc, log, lambda: 'expired publish quarantine: 1' in log.read_text())
    assert 'publish quarantine deferred:' in log.read_text()
    assert_unknown(before[stage], snapshot(db)[stage])
    assert tick()[0] == 0
    assert db.sql("SELECT count(*) FROM operation_inbox WHERE status='pending'") == '0'
    assert db.sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'") == '0'
    assert db.sql("SELECT count(*) FROM outbox_events WHERE event_type<>'workflow.publish.finished'") == '0'
    assert db.sql('SELECT count(*) FROM publish_jobs') == str(len(before))
    print('PASS production resident clears eligible work behind 101 deferred; no retry, claim, publish or cleanup queued', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--c', required=True, type=Path)
    parser.add_argument('--parent-netns', required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vr-publish-quarantine-') as directory:
        root = Path(directory)
        env = {'PATH': PATH, 'HOME': directory}
        namespace_check(env, args.parent_netns)
        db = Fixture(root, env)
        try:
            db.init()
            exercise(db, args.c.resolve(strict=True))
        finally:
            db.close()


if __name__ == '__main__':
    main()
