#!/usr/bin/env python3
"""Read-only publish cleanup event decisions; private migrated PG18, no consumers."""
from datetime import datetime, timedelta
import json
import os
from pathlib import Path
import sys
import tempfile
from uuid import UUID

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

QUERY = Path(__file__).with_suffix('.sql')
CLOCK = '2025-01-02T12:00:00+00:00'
AS_OF = f"'{CLOCK}'::timestamptz"
DUE = f"{AS_OF}-interval '1 second'"
FINISH = f"{AS_OF}-interval '24 hours'"
BILI = {'platform': 'bilibili'}
DY = {'platform': 'douyin', 'account_id': 'fixture-dy', 'key': 'douyin:fixture-dy'}


def target_json(value):
    return "'" + json.dumps(value).replace("'", "''") + "'::jsonb"


def snapshot(f):
    tables = ('tasks', 'publish_batches', 'publish_jobs', 'outbox_events', 'operation_inbox',
              'pipeline_runs', 'workflow_events', 'subtitle_jobs', 'render_jobs', 'render_executions',
              'dubbing_jobs', 'assets', 'subtitles', 'storage_objects', 'storage_object_refs',
              'storage_workdirs', 'app_settings')
    # Snapshot whole rows, including leases, counters, hold times, payloads and references.
    return f.sql('SELECT md5(jsonb_build_array(' + ','.join(
        f'(SELECT jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)) FROM {table} t)' for table in tables
    ) + ')::text)')


def verify(f):
    cases, seeds = [], []

    def add(name, decision, reason, *, recheck=None, targets=None, owner='rust', task_status='published',
            finished=FINISH, batch_state='succeeded', event_patch=None, extra=None, as_of=AS_OF):
        offset = (len(cases)+1) * 100
        t, b, e, j, w, b2, b3 = (str(UUID(int=offset+i)) for i in range(7))
        key = f'publish-cleanup:{b}'
        seeds.append(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES('{t}','local','own','{task_status}','{owner}');
          INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at,created_at)
          VALUES('{b}','{t}','{batch_state}',{target_json([BILI] if targets is None else targets)},
                 {finished},{AS_OF}-interval '2 days');
          INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,
                                    status,available_at)
          VALUES('{e}','publish.cleanup','publish_batch','{b}','rust.publish.cleanup',
                 {target_json({'args': [t, b]})},'{key}','native_pending',{DUE});""")
        if event_patch:
            seeds.append(f"UPDATE outbox_events SET {event_patch} WHERE id='{e}';")
        if extra:
            seeds.append(extra(t=t, b=b, e=e, j=j, w=w, b2=b2, b3=b3, key=key))
        cases.append((name, e, as_of, decision, reason, recheck))
        return t, w

    def prior(engine, status, completed):
        return lambda j, key, **_: f"""INSERT INTO operation_inbox
            (id,operation_key,runtime_engine,status,completed_at)
            VALUES('{j}','{key}','{engine}','{status}',{completed});"""

    def another(targets, *, when=FINISH, state='succeeded', created=f"{AS_OF}-interval '2 days'"):
        # Equal created_at by default: higher UUID wins the tie.
        return lambda t, b2, **_: f"""INSERT INTO publish_batches
            (id,task_id,state,expected_targets,finished_at,created_at)
            VALUES('{b2}','{t}','{state}',{target_json(targets)},{when},{created});"""

    def job(state, response_sql='NULL', external_id='NULL'):
        return lambda t, b, j, **_: f"""INSERT INTO publish_jobs
            (id,task_id,batch_id,platform,state,response_json,external_id)
            VALUES('{j}','{t}','{b}','bilibili','{state}',{response_sql},{external_id});"""

    def pipeline(engine, state):
        return lambda t, w, **_: f"""INSERT INTO pipeline_runs(id,task_id,workflow_name,engine,state)
            VALUES('{w}','{t}','fixture-cleanup','{engine}','{state}');"""

    def p2_pending(t, w, j, **_):
        return f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES('{w}','{t}',1,'succeeded','cleanup',{target_json({'post_publish_p2': j})});"""

    def active_inbox(t, j, **_):
        return f"""INSERT INTO operation_inbox(id,operation_key,task_id,status)
            VALUES('{j}','fixture-active:{j}','{t}','unknown');"""

    def native_render(remaining):
        return lambda t, j, w, **_: f"""
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
              VALUES('{w}','{t}',1,'succeeded','cleanup');
            INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,generation,status)
              VALUES('{j}','fixture-render:{j}','rust-v2','{w}','{t}','render',1,'completed');
            INSERT INTO render_executions(id,job_id,task_id,workflow_id,runtime_engine,state,lease_until)
              VALUES(gen_random_uuid(),'{j}','{t}','{w}','rust-v2','succeeded',{AS_OF}+interval '{remaining}');"""

    def dubbing(age):
        return lambda t, j, **_: f"""INSERT INTO dubbing_jobs(id,task_id,status,updated_at)
            VALUES('{j}','{t}','needs_review',{AS_OF}-interval '{age}');"""

    def historical_p2(state):
        return lambda t, j, w, **_: f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,
              status,request_json,p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at)
            VALUES ('{w}','fixture-dubbing:{w}','python','{t}','completed','{{}}',NULL,NULL,NULL,NULL,NULL,NULL,NULL),
                   ('{j}','fixture-p2:{j}','rust-historical-p2-append','{t}','completed',
                    jsonb_build_object('publish_job_id','{j}'),'{w}',1,'fixture-p2.mp4','fixture','{state}',1,{DUE});"""

    def sau(status):
        return lambda t, j, w, **_: f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,
               stage,status,sau_platform,sau_account_id,sau_video_key,sau_fingerprint,attempt_count,max_attempts)
            VALUES('{j}','fixture-sau:{j}','rust-v2','{t}','sau_publish','{status}',
                   'douyin','{w}','fixture-output.mp4','synthetic',1,1);"""

    t, w = add('24h equality; asset TTL=0', 'review_storage', 'event_preconditions_met')
    key, path = f'v2/raw/{t}/media-sentinel.mp4', f'v2/raw/{t}'
    sentinel = f.root / key
    sentinel.parent.mkdir(parents=True)
    sentinel.write_bytes(b'synthetic cleanup sentinel')
    seeds.append(f"""INSERT INTO app_settings(key,value_json)
      VALUES('storage.retention','{{"asset_ttl_days":0}}');
      INSERT INTO assets(id,task_id,kind,storage_key,size_bytes)
        VALUES(gen_random_uuid(),'{t}','video_raw','{key}',{sentinel.stat().st_size});
      INSERT INTO storage_objects(storage_key,size_bytes,retain_until,manual_hold_until)
        VALUES('{key}',{sentinel.stat().st_size},{DUE},{AS_OF}+interval '7 days');
      INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
        VALUES('{key}','task','{t}','raw'),('{key}','fixture-other','{w}','consumer');
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
        VALUES('{w}','{t}',1,'succeeded','cleanup');
      INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at)
        VALUES('{path}','{t}','{w}',{DUE});""")

    add('one microsecond early', 'wait', 'target_retention_window', recheck=0,
        as_of=f"{AS_OF}-interval '1 microsecond'")
    add('not due', 'wait', 'event_not_due', recheck=3600,
        event_patch=f"available_at={AS_OF}+interval '1 hour'")
    add('unbounded availability', 'held', 'invalid_availability', event_patch="available_at='infinity'")
    add('invalid clock', 'held', 'invalid_fixture_clock', as_of="'infinity'")
    add('legacy pending', 'ignore', 'not_native_pending_cleanup', event_patch="status='pending'")
    add('completed event', 'ignore', 'not_native_pending_cleanup', event_patch="status='native_completed'")
    for patch in ("event_type='wrong'", "aggregate_type='task'", "aggregate_id='non-uuid'",
                  "operation_key='legacy-mismatch'", "args_json='{}'",
                  "args_json=jsonb_set(args_json,'{kwargs}','{\"fixture\":true}')",
                  "args_json=jsonb_set(args_json,'{kwargs}','null')"):
        add(patch, 'held', 'envelope_mismatch', event_patch=patch)
    add('empty kwargs', 'review_storage', 'event_preconditions_met',
        event_patch="args_json=jsonb_set(args_json,'{kwargs}','{}')")
    for patch in ('attempt_count=1', "lease_owner='before'", f'lease_until={DUE}',
                  f'heartbeat_at={DUE}', f'delivered_at={DUE}'):
        add(patch, 'held', 'takeover_fence', event_patch=patch)
    add('completed receipt', 'would_ack', 'existing_completed',
        extra=prior('rust-publish-batch', 'completed', DUE))
    add('same-key foreign completed receipt', 'held', 'operation_requires_reconciliation', recheck=1800,
        extra=prior('python', 'completed', DUE))
    add('same-key incomplete receipt', 'held', 'operation_requires_reconciliation', recheck=1800,
        extra=prior('rust-publish-batch', 'unknown', 'NULL'))
    add('completed without timestamp', 'held', 'operation_requires_reconciliation', recheck=1800,
        extra=prior('rust-publish-batch', 'completed', 'NULL'))
    add('completed with nonfinite timestamp', 'held', 'operation_requires_reconciliation', recheck=1800,
        extra=prior('rust-publish-batch', 'completed', "'infinity'"))
    add('foreign task', 'held', 'foreign_task_owner', recheck=1800, owner='python')
    add('active historical workflow', 'held', 'historical_workflow_active', recheck=1800,
        extra=pipeline('hatchet', 'running'))
    add('terminal historical workflow', 'review_storage', 'event_preconditions_met',
        extra=pipeline('hatchet', 'succeeded'))
    add('already scheduled takes precedence', 'would_ack', 'already_scheduled', task_status='canceled',
        extra=lambda b, **_: f"UPDATE publish_batches SET cleanup_enqueued_at={DUE} WHERE id='{b}';")
    add('superseded via normalized default account and UUID tiebreak', 'would_ack', 'superseded',
        extra=another([{'platform': 'bilibili', 'account_id': 'default'}]))
    add('a separate account is still current', 'wait', 'targets_not_successful', recheck=600,
        extra=another([{'platform': 'bilibili', 'account_id': 'fixture-second'}], state='failed'))
    add('marker batch ignored', 'review_storage', 'event_preconditions_met', extra=another([], state='active'))
    add('only one target superseded; old batch remains current for other', 'review_storage',
        'event_preconditions_met', targets=[BILI, DY], extra=another([DY]))
    add('canceled current batch', 'would_ack', 'canceled', task_status='canceled')
    add('task not published', 'wait', 'targets_not_successful', recheck=600, task_status='failed')
    add('another current target partial failure', 'wait', 'targets_not_successful', recheck=600,
        extra=another([DY], state='partial_failed'))
    add('newest current target sets 24h due', 'wait', 'target_retention_window', recheck=7200,
        extra=another([DY], when=f"{AS_OF}-interval '22 hours'"))
    add('another target missing finish', 'wait', 'target_finish_missing', recheck=600,
        extra=another([DY], when='NULL'))
    add('nonfinite finish', 'held', 'invalid_target_finish', finished="'-infinity'")
    for invalid in ({}, [BILI, {'platform': 'bilibili', 'account_id': 'default'}],
                    [{'platform': 'bilibili', 'key': 'bilibili:foreign'}],
                    [{'platform': 'youtube'}], [{'platform': 'douyin', 'account_id': str(i)} for i in range(65)]):
        add('malformed historical target set', 'held', 'invalid_target_set', extra=another(invalid))
    add('unresolved publish job', 'wait', 'active_or_unresolved_media_work', recheck=600, extra=job('unknown'))
    unverified = target_json({'runtime': 'rust', 'receipt_verified': False})
    add('unverified submitted receipt', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=job('submitted', unverified))
    add('submitted with external ID', 'review_storage', 'event_preconditions_met',
        extra=job('submitted', unverified, "'synthetic-id'"))
    add('unknown inbox operation', 'wait', 'active_or_unresolved_media_work', recheck=600, extra=active_inbox)
    add('queued subtitles', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=lambda t, j, **_: f"INSERT INTO subtitle_jobs(id,task_id) VALUES('{j}','{t}');")
    add('running render', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=lambda t, j, **_: f"INSERT INTO render_jobs(id,task_id,status) VALUES('{j}','{t}','running');")
    add('pending post-publish P2', 'wait', 'active_or_unresolved_media_work', recheck=600, extra=p2_pending)
    add('native render still leased', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=native_render('1 microsecond'))
    add('terminal render lease expired', 'review_storage', 'event_preconditions_met', extra=native_render('0 seconds'))
    add('recent dubbing needs review', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=dubbing('6 days'))
    add('dubbing review outside seven-day window', 'review_storage', 'event_preconditions_met', extra=dubbing('7 days'))
    add('unknown historical P2 behind completed operation', 'wait', 'active_or_unresolved_media_work', recheck=600,
        extra=historical_p2('unknown'))
    add('confirmed historical P2', 'review_storage', 'event_preconditions_met', extra=historical_p2('published'))
    add('accepted SAU not settled', 'wait', 'active_or_unresolved_media_work', recheck=600, extra=sau('accepted'))
    add('submitted SAU allowed at event layer', 'review_storage', 'event_preconditions_met', extra=sau('submitted'))
    cases.append(('unknown event', str(UUID(int=1)), AS_OF, 'ignore', 'missing_event', None))
    f.sql('BEGIN;' + ''.join(seeds) + 'COMMIT;')

    before = snapshot(f), sentinel.stat().st_ino, sentinel.stat().st_mtime_ns, sentinel.read_bytes()
    query = QUERY.read_text(encoding='utf-8')
    request = "\n".join(f"EXECUTE audit_cleanup_event('{e}',{as_of});" for _, e, as_of, *_ in cases)
    results = f.sql(f"""BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
      SET LOCAL lock_timeout='250ms'; SET LOCAL statement_timeout='2s'; SET LOCAL TIME ZONE 'UTC';
      SELECT current_setting('transaction_isolation'),current_setting('transaction_read_only');
      PREPARE audit_cleanup_event(uuid,timestamptz) AS {query}
      {request}
      SELECT pg_current_xact_id_if_assigned() IS NULL; ROLLBACK;""").splitlines()
    assert results[0] == 'repeatable read|on' and results[-1] == 't', results
    epoch = datetime.fromisoformat(CLOCK)
    for (name, _, _, decision, reason, recheck), row in zip(cases, results[1:-1], strict=True):
        expected = None if recheck is None else (epoch+timedelta(seconds=recheck)).isoformat()
        assert json.loads(row) == {'decision': decision, 'reason': reason, 'next_recheck_at': expected,
                                   'storage_analysis': 'not_evaluated', 'read_only': True,
                                   'deletion_authorized': False}, (name, row)
    assert before == (snapshot(f), sentinel.stat().st_ino, sentinel.stat().st_mtime_ns, sentinel.read_bytes())
    print(f'PASS publish cleanup audit: {len(cases)} cases, read-only snapshot, rows and sentinel unchanged')


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    env = {'PATH': PATH, 'LC_ALL': 'C'}
    if len(sys.argv) == 1:
        os.execvpe('unshare', ['unshare', '-mn', '--', sys.executable, '-B', str(Path(__file__).resolve()),
                   os.readlink('/proc/self/ns/net'), os.readlink('/proc/self/ns/mnt')], env)
    assert len(sys.argv) == 3 and os.readlink('/proc/self/ns/mnt') != sys.argv[2]
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='vr-publish-cleanup-audit-', dir='/tmp') as tmp:
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f)
        finally:
            f.close()


if __name__ == '__main__':
    main()
