#!/usr/bin/env python3
"""Exercise actual C receipt routes and workers in a private PG18 namespace."""
import argparse
import hashlib
import http.client
import json
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from render_receipt_worker_resident import seed, status, success
from worker_consumption_isolated import wait_for
from worker_reboot_startup import api_ready, invoke, resident


def snapshot(f, item):
    return f.sql(f"""SELECT jsonb_build_array(to_jsonb(t),to_jsonb(w),to_jsonb(e),
        (SELECT jsonb_agg(to_jsonb(j) ORDER BY j.id) FROM operation_inbox j WHERE j.workflow_id=w.id),
        (SELECT jsonb_agg(to_jsonb(v) ORDER BY v.id) FROM workflow_events v WHERE v.workflow_id=w.id))
        FROM render_executions e JOIN pipeline_runs w ON w.id=e.workflow_id
        JOIN tasks t ON t.id=w.task_id WHERE e.id='{item[0]}'""")


def render(f, binary, env):
    result = invoke(binary, 'render-tick', env)
    assert result.returncode == 0, result
    return result


def drift(f, binary, env):
    held = []
    for state in ('uploading', 'completed', 'failed', 'paused', 'queued'):
        for change in ("UPDATE pipeline_runs SET generation=2 WHERE id='@w'",
                       "UPDATE pipeline_runs SET current_stage='cleanup' WHERE id='@w'",
                       "UPDATE tasks SET stopped_status='subtitle_ready' WHERE id='@t'",
                       "UPDATE tasks SET status='canceled' WHERE id='@t'",
                       "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)"
                       " VALUES(gen_random_uuid(),'@t',2,'running','download')"):
            item = seed(f, state=state, proof=state not in ('failed', 'queued'), lease=-20 if state == 'uploading' else None)
            f.sql(change.replace('@w', item[2]).replace('@t', item[3].split('/')[2]))
            held.append(item)
    before = [snapshot(f, item) for item in held]
    good = seed(f)
    result = render(f, binary, env)
    assert result.stdout == 'settled render receipts: 1\n', result
    success(f, good)
    assert [snapshot(f, item) for item in held] == before
    print('PASS stale generation/cursor, stopped, canceled and superseded upload/completed/failed/paused/queued unchanged')


def callback(f, binary, env):
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    token, worker = secrets.token_hex(32), uuid4()
    f.sql(f"""INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash)
        VALUES('{worker}','{worker}','Fixture','linux','{hashlib.sha256(token.encode()).hexdigest()}')""")

    def call(item, action):
        payload = {'fence_token': 'fixture-fence'}
        if action == 'complete':
            payload.update(output={}, output_asset_id=f.sql(
                f"SELECT uploaded_asset_id FROM render_executions WHERE id='{item[0]}'"))
        else:
            payload.update(error='synthetic render failure', retryable=False)
        client = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
        try:
            client.request('POST', f'/render-workers/v1/executions/{item[0]}/{action}', json.dumps(payload),
                           {'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json'})
            return client.getresponse().status
        finally:
            client.close()

    with resident(binary, 'api', dict(env, VIDEOROLL_V2_BIND=f'127.0.0.1:{port}'), f.root / 'api.log') as p:
        wait_for(p, lambda: api_ready(port))
        for action in ('complete', 'fail'):
            item = seed(f, state='running', lease=900, proof=action == 'complete')
            e, j, w, _ = item
            f.sql(f"""UPDATE render_executions SET worker_id='{worker}',fence_token='fixture-fence' WHERE id='{e}';
                UPDATE pipeline_runs SET generation=2 WHERE id='{w}'""")
            for change in ('generation=2', "generation=1,current_stage='cleanup'"):
                f.sql(f"UPDATE pipeline_runs SET {change} WHERE id='{w}'")
                before = snapshot(f, item)
                assert call(item, action) == 409 and snapshot(f, item) == before
            f.sql(f"UPDATE pipeline_runs SET current_stage='render' WHERE id='{w}'")
            if action == 'complete':
                # Force the first transaction to commit but the second to encounter a key collision.
                f.sql(f"INSERT INTO operation_inbox(id,operation_key) VALUES(gen_random_uuid(),'vr2:{w}:dubbing:1')")
                assert call(item, action) == 409 and status(f, item) == 'completed|awaiting|true'
                f.sql(f"DELETE FROM operation_inbox WHERE operation_key='vr2:{w}:dubbing:1';"
                      f"UPDATE pipeline_runs SET current_stage='cleanup' WHERE id='{w}'")
                before = snapshot(f, item)
                assert call(item, action) == 409 and snapshot(f, item) == before
                f.sql(f"UPDATE pipeline_runs SET current_stage='render' WHERE id='{w}'")
                assert call(item, action) == 200
                success(f, item)
                before = snapshot(f, item)
                assert call(item, action) == 200 and snapshot(f, item) == before
            else:
                assert call(item, action) == 200 and status(f, item) == 'failed|failed|true'
    print('PASS HTTP complete/fail parent fences, second transaction conflict, held retry and immutable replay')


def successors(f, binary, env):
    for parallel, suppressed in ((False, False), (True, False), (False, True)):
        item = seed(f)
        e, j, w, _ = item
        stage = 'publish' if parallel else 'dubbing'
        if parallel:
            f.sql(f"""UPDATE pipeline_runs SET request_json='{{"parallel_youdub":true}}' WHERE id='{w}'""")
        if suppressed:
            f.sql(f"""CREATE FUNCTION omit_successor() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN RETURN NULL; END $$; CREATE TRIGGER omit_successor BEFORE INSERT ON operation_inbox
                FOR EACH ROW WHEN (NEW.workflow_id='{w}') EXECUTE FUNCTION omit_successor()""")
        else:
            f.sql(f"INSERT INTO operation_inbox(id,operation_key) VALUES(gen_random_uuid(),'vr2:{w}:{stage}:1')")
        result = render(f, binary, env)
        assert 'deferred' in result.stderr and '(409)' in result.stderr, result
        assert status(f, item) == 'completed|awaiting|true'
        assert f.sql(f"""SELECT current_stage,(SELECT count(*) FROM operation_inbox WHERE workflow_id=w.id),
            (SELECT count(*) FROM workflow_events WHERE workflow_id=w.id) FROM pipeline_runs w WHERE id='{w}'""") == 'render|1|0'
        if suppressed:
            f.sql('DROP TRIGGER omit_successor ON operation_inbox; DROP FUNCTION omit_successor()')
        else:
            f.sql(f"DELETE FROM operation_inbox WHERE operation_key='vr2:{w}:{stage}:1'")
        render(f, binary, env)
        assert f.sql(f"""SELECT w.current_stage,j.stage,j.status FROM pipeline_runs w JOIN operation_inbox j
            ON j.workflow_id=w.id AND j.task_id=w.task_id AND j.generation=w.generation
            WHERE w.id='{w}' AND j.id<>'{j}'""") == f'{stage}|{stage}|pending'
    print('PASS both successor key collisions and BEFORE INSERT suppression roll back; retry creates one job')


def side_branches(f, binary, env):
    for stage, flag, failed in (('render', 'parallel_youdub', False), ('publish', 'parallel_echo', False),
                                ('render', 'parallel_youdub', True), ('dubbing', 'post_publish_p2', False)):
        item = seed(f, mode='dub_burn_in', state='failed' if failed else 'uploading', proof=not failed, lease=None if failed else -1)
        w = item[2]
        config = {flag: str(uuid4()) if stage == 'dubbing' else True}
        f.sql(f"UPDATE pipeline_runs SET current_stage='{stage}',request_json='{json.dumps(config)}' WHERE id='{w}'")
        if stage == 'dubbing':
            f.sql(f"UPDATE tasks SET status='published' WHERE id='{item[3].split('/')[2]}'")
        task_before = f.sql(f"SELECT to_jsonb(t) FROM tasks t WHERE id='{item[3].split('/')[2]}'")
        render(f, binary, env)
        assert status(f, item) == ('failed|failed|true' if failed else 'completed|succeeded|true')
        assert f.sql(f"SELECT state,current_stage FROM pipeline_runs WHERE id='{w}'") == (
            'succeeded|dubbing' if stage == 'dubbing' else 'running|' + stage)
        assert f.sql(f"SELECT to_jsonb(t) FROM tasks t WHERE id='{item[3].split('/')[2]}'") == task_before
        event = 'render.remote_failed' if failed else 'job.succeeded'
        assert f.sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' AND kind='{event}'") == '1'
        assert f.sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' AND kind='workflow.succeeded'") == '0'
        if not failed:
            branch = 'post_publish' if stage == 'dubbing' else 'parallel'
            assert f.sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' AND kind='workflow.{branch}_dubbing_completed'") == '1'
    print('PASS early parallel P2 success/failure leaves P1 intact; published P2 completes at dubbing only')


def skips(f, binary, env):
    env = dict(env, VIDEOROLL_V2_STANDALONE='true', VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true',
               VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER='true', VIDEOROLL_V2_REMOTE_RENDER='true')
    ready = []
    for case in ('disabled', 'silent', 'publish-enabled', 'bad-pin', 'bad-receipt', 'active', 'bad-publish'):
        item = seed(f)
        e, j, w, key = item
        t = key.split('/')[2]
        config = {'auto_dub_p2': case == 'silent', 'auto_publish': case == 'publish-enabled'}
        if case == 'publish-enabled':
            config['auto_publish_platforms'] = ['bilibili']
        f.sql(f"""UPDATE pipeline_runs SET request_json='{json.dumps(config)}' WHERE id='{w}';
            UPDATE operation_inbox SET operation_key='vr2:{w}:render:1' WHERE id='{j}'""")
        if case == 'silent':
            f.sql(f"""INSERT INTO vr2_jobs(id,task_id,workflow_id,stage,generation,operation_key,state,result)
                VALUES(gen_random_uuid(),'{t}','{w}','subtitle',1,'vr2:{w}:subtitle:1','succeeded','{{"no_speech":true}}')""")
        render(f, binary, env)
        success(f, item)
        assert f.sql(f"SELECT status FROM tasks WHERE id='{t}'") == 'rendered'
        if case == 'bad-pin':
            f.sql(f"UPDATE storage_object_refs SET owner_id=gen_random_uuid() WHERE storage_key='{key}'")
        if case == 'bad-receipt':
            f.sql(f"UPDATE operation_inbox SET result_json='{{}}' WHERE id='{j}'")
        if case == 'active':
            f.sql(f"UPDATE render_executions SET state='uploading',lease_until=now()+interval '1 hour' WHERE id='{e}'")
        prior = snapshot(f, item)
        if case == 'silent':
            with resident(binary, 'dubbing-worker', dict(env, VIDEOROLL_V2_C_DUBBING_SKIP_ONLY='true'),
                          f.root / 'skip.log') as p:
                wait_for(p, lambda: f.sql(f"SELECT current_stage FROM pipeline_runs WHERE id='{w}'") == 'publish')
        else:
            result = subprocess.run([binary, 'dubbing-tick', t, w], env=env, text=True, capture_output=True, timeout=10)
            if case in ('bad-pin', 'bad-receipt', 'active'):
                assert 'handed-off' not in result.stdout and snapshot(f, item) == prior, result
                continue
            assert result.returncode == 0 and result.stdout.strip() == 'handed-off', result
        reason = f.sql(f"SELECT result->>'skipped' FROM vr2_jobs WHERE workflow_id='{w}' AND stage='dubbing'")
        assert ('no credible speech' if case == 'silent' else 'disabled') in reason
        if case == 'bad-publish':
            f.sql(f"UPDATE storage_objects SET checksum_sha256=repeat('0',64) WHERE storage_key='{key}'")
        ready.append((case, item, snapshot(f, item)))
    ids = ','.join(f"'{item[2]}'" for case, item, _ in ready if case in ('silent', 'disabled'))
    with resident(binary, 'publish-worker', env, f.root / 'publish.log') as p:
        wait_for(p, lambda: f.sql(f"SELECT count(*) FROM pipeline_runs WHERE id IN ({ids}) AND state='succeeded'") == '2')
        enabled = next(item[2] for case, item, _ in ready if case == 'publish-enabled')
        wait_for(p, lambda: f.sql(f"SELECT starts_with(COALESCE(last_error,''),'auto_publish_blocked:remote_p1_skip_only:') "
                                 f"FROM operation_inbox WHERE workflow_id='{enabled}' AND stage='publish'") == 't')
    for case, item, previous in ready:
        if case == 'bad-publish':
            assert snapshot(f, item) == previous
            continue
        if case == 'publish-enabled':
            w = item[2]
            assert f.sql(f"""SELECT w.current_stage,j.status,j.attempt_count,j.lease_token IS NULL,
                j.available_at>now(),j.last_error FROM pipeline_runs w JOIN operation_inbox j
                ON j.workflow_id=w.id AND j.stage='publish' WHERE w.id='{w}'""").startswith(
                'publish|pending|0|t|t|auto_publish_blocked:remote_p1_skip_only:')
            assert 'auto_publish to false' in f.sql(
                f"SELECT last_error FROM operation_inbox WHERE workflow_id='{w}' AND stage='publish'")
            assert f.sql(f"SELECT count(*) FROM workflow_events e JOIN operation_inbox j ON j.id=e.job_id "
                         f"WHERE j.workflow_id='{w}' AND j.stage='publish'") == '0'
            # Backoff does not spin or emit duplicate claims/receipts.
            blocked = snapshot(f, item)
            with resident(binary, 'publish-worker', env, f.root / 'blocked.log') as p:
                wait_for(p, lambda: f.sql("SELECT count(*) FROM pg_stat_activity WHERE pid<>pg_backend_pid() "
                                         "AND state='idle' AND query='COMMIT'") == '1')
            assert snapshot(f, item) == blocked
            # Following the stored action resumes the existing skip-only flow.
            f.sql(f"UPDATE pipeline_runs SET request_json=jsonb_set(request_json,'{{auto_publish}}','false') WHERE id='{w}';"
                  f"UPDATE operation_inbox SET available_at=now() WHERE workflow_id='{w}' AND stage='publish'")
            with resident(binary, 'publish-worker', env, f.root / 'resume.log') as p:
                wait_for(p, lambda: f.sql(f"SELECT state FROM pipeline_runs WHERE id='{w}'") == 'succeeded')
            assert f.sql(f"SELECT count(*) FROM workflow_events e JOIN operation_inbox j ON j.id=e.job_id "
                         f"WHERE j.workflow_id='{w}' AND j.stage='publish' AND e.kind='job.claimed'") == '1'
        e, j, w, key = item
        assert f.sql(f"""SELECT w.current_stage,w.state,r.external_ticket=e.id::text,r.result_json=e.output_json,
            (SELECT count(*) FROM vr2_jobs WHERE workflow_id=w.id AND stage IN ('publish','cleanup')
              AND state='succeeded' AND result ? 'skipped') FROM pipeline_runs w JOIN operation_inbox r ON r.workflow_id=w.id
            JOIN render_executions e ON e.job_id=r.id WHERE e.id='{e}'""") == 'cleanup|succeeded|t|t|2'
        assert (f.root / key).is_file()
    assert f.sql('SELECT (SELECT count(*) FROM publish_jobs),(SELECT count(*) FROM publish_batches)') == '0|0'
    print('PASS remote P1 skips to cleanup; enabled auto publish has actionable block/no attempts/no events, then resumes when disabled; corrupted evidence held')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--c', required=True, type=Path)
    parser.add_argument('--parent-netns', required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vr-lifecycle-') as tmp:
        env = {'PATH': PATH, 'HOME': tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            assert int(f.sql('SHOW server_version_num')) // 10000 == 18
            env = dict(env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_STORAGE_ROOT=tmp)
            for check in (drift, callback, successors, side_branches, skips):
                check(f, args.c.resolve(strict=True), env)
        finally:
            f.close()


if __name__ == '__main__':
    main()
