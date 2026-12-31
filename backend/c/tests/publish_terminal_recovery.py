#!/usr/bin/env python3
"""PG18: disabled publication and exhausted Bilibili preparation are terminal."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

from bili_subtitle_reconcile_tick import SEED, TICK
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


def prepare_syncs(db, prefix):
    db.sql(f"""
        SELECT seed('{prefix}-expired','running'); SELECT seed('{prefix}-old','retry');
        SELECT seed('{prefix}-send','submitting'); SELECT seed('{prefix}-again','running');
        UPDATE operation_inbox SET bili_sync_attempts=CASE WHEN operation_key='{prefix}-again' THEN 7 ELSE 8 END
          WHERE operation_key LIKE '{prefix}-%' AND stage='publish';
        UPDATE vr2_workflows SET configuration='{{"bilibili_direct_v1":{{}}}}'
          WHERE id IN (SELECT workflow_id FROM operation_inbox WHERE operation_key LIKE '{prefix}-%');
    """)


def check_syncs(db, prefix):
    rows = db.sql(f"""
        SELECT split_part(j.operation_key,'-',2),s.state,s.attempts,s.lease_token IS NULL,
          s.lease_until IS NULL,s.last_error IS NOT NULL,
          (SELECT count(*) FROM refs r WHERE r.operation_key=j.operation_key)
        FROM vr2_bilibili_subtitle_syncs s JOIN operation_inbox j ON j.id=s.publish_job_id
        WHERE j.operation_key LIKE '{prefix}-%' ORDER BY 1
    """)
    assert rows.splitlines() == ['again|retry|7|t|t|t|2', 'expired|failed|8|t|t|t|0',
                                 'old|failed|8|t|t|t|0', 'send|unknown|8|t|t|t|2'], rows
    print(prefix, rows, flush=True)


def prepare_skip(db, status, parallel):
    task, flow = uuid4(), uuid4()
    db.sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES('{task}','local','own','rendered','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          VALUES('{flow}','{task}',1,'running','publish',
            '{{"auto_publish":false,"parallel_youdub":{str(parallel).lower()},"dubbing":{{"enabled":true}}}}');
        INSERT INTO operation_inbox(id,task_id,workflow_id,generation,stage,status,operation_key,
          request_json,max_attempts,runtime_engine)
          SELECT gen_random_uuid(),'{task}','{flow}',1,s,st,'vr2:{flow}:'||s||':1','{{}}',n,'rust-v2'
          FROM (VALUES ('render','succeeded',3),('dubbing','{status}',2),('publish','pending',1))a(s,st,n);
    """)
    return flow


def run_worker(db, binary, env, query, expected, **gates):
    process = subprocess.Popen([binary, 'publish-worker'], env=dict(env, **gates))
    try:
        deadline = time.monotonic() + 12
        while db.sql(query) != expected:
            assert process.poll() is None and time.monotonic() < deadline, db.sql(query)
            time.sleep(.2)
    finally:
        process.terminate()
        assert process.wait(timeout=6) == 0


def exercise(db, binary):
    assert int(db.sql('SHOW server_version_num')) // 10000 == 18
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root), VIDEOROLL_V2_STANDALONE='true',
               VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true')
    failed = prepare_skip(db, 'failed', True)
    success = prepare_skip(db, 'succeeded', True)
    serial = prepare_skip(db, 'failed', False)
    run_worker(db, binary, env, f"SELECT count(*) FROM vr2_workflows WHERE id IN ('{failed}','{success}')"
               " AND state='succeeded'", '2', VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER='true')
    rows = db.sql(f"""
        SELECT d.status,w.state,w.current_stage,p.status,coalesce(e.details->>'warning','-')
        FROM vr2_workflows w JOIN operation_inbox d ON d.workflow_id=w.id AND d.stage='dubbing'
        JOIN operation_inbox p ON p.workflow_id=w.id AND p.stage='publish'
        LEFT JOIN workflow_events e ON e.workflow_id=w.id AND e.kind='workflow.succeeded'
        WHERE w.id IN ('{failed}','{success}','{serial}') ORDER BY 1,2
    """)
    assert rows.splitlines() == ['failed|running|publish|pending|-',
                                 'failed|succeeded|cleanup|succeeded|parallel_youdub_failed',
                                 'succeeded|succeeded|cleanup|succeeded|-'], rows
    print('skip', rows, flush=True)
    db.sql(SEED)
    prepare_syncs(db, 'native')
    env['VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI'] = 'true'
    run_worker(db, binary, env, "SELECT count(*) FROM vr2_bilibili_subtitle_syncs WHERE state='failed'",
               '2', VIDEOROLL_V2_C_BILIBILI_SUBTITLE_WORKER='true')
    check_syncs(db, 'native')
    prepare_syncs(db, 'reconcile')
    result = subprocess.run([binary, TICK], env=env, check=True, capture_output=True, text=True, timeout=10)
    assert 'failed=2' in result.stdout and 'released=4' in result.stdout, result
    check_syncs(db, 'reconcile')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--c', type=Path, required=True)
    parser.add_argument('--parent-netns', required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vr-terminal-') as directory:
        env = {'PATH': PATH, 'HOME': directory}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(Path(directory), env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True))
        finally:
            fixture.close()
