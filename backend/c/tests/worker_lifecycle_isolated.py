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
    for state in ('uploading', 'completed', 'failed'):
        for change in ("UPDATE pipeline_runs SET generation=2 WHERE id='@w'",
                       "UPDATE pipeline_runs SET current_stage='cleanup' WHERE id='@w'",
                       "UPDATE tasks SET stopped_status='subtitle_ready' WHERE id='@t'",
                       "UPDATE tasks SET status='canceled' WHERE id='@t'",
                       "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)"
                       " VALUES(gen_random_uuid(),'@t',2,'running','download')"):
            item = seed(f, state=state, proof=state != 'failed', lease=-20 if state == 'uploading' else None)
            f.sql(change.replace('@w', item[2]).replace('@t', item[3].split('/')[2]))
            held.append(item)
    before = [snapshot(f, item) for item in held]
    good = seed(f)
    result = render(f, binary, env)
    assert result.stdout == 'settled render receipts: 1\n', result
    success(f, good)
    assert [snapshot(f, item) for item in held] == before
    print('PASS stale generation/cursor, stopped, canceled and superseded upload/completed/failed unchanged')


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
        render(f, binary, env)
        assert status(f, item) == ('failed|failed|true' if failed else 'completed|succeeded|true')
        assert f.sql(f"SELECT state,current_stage FROM pipeline_runs WHERE id='{w}'") == (
            'succeeded|dubbing' if stage == 'dubbing' else 'running|' + stage)
    print('PASS early parallel P2 success/failure leaves P1 intact; published P2 completes at dubbing only')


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
            for check in (drift, callback, successors, side_branches):
                check(f, args.c.resolve(strict=True), env)
        finally:
            f.close()


if __name__ == '__main__':
    main()
