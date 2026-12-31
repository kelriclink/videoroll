#!/usr/bin/env python3
"""Run with VIDEOROLL_C_TEST_BINARY set. Uses disposable PG18 and local media only."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlencode
from uuid import uuid4

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')  # shared fixture, C only
import downloaded_metadata_differential as media
import source_recovery_differential as f


def check(root, db, port):
    def page(**params):
        code, rows = f.request(port, '/api/v1/tasks?' + urlencode(params))
        assert code == 200, (code, rows)
        return rows

    def tick(name):
        subprocess.run([f.C, name], env=f.env_for(root, db), check=True, timeout=15)

    ids = sorted([str(uuid4()) for _ in range(6)], reverse=True)
    old = ids[-1]
    for task in ids:
        f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at) "
              f"VALUES('{task}','local','own','failed','rust','2021-01-01T00:00:00.000123Z')")
    first = page(limit=3, status='FAILED')
    assert [t['id'] for t in first] == ids[:3]
    cursor = first[-1]['created_at'] + '|' + first[-1]['id']
    # Three rows remain: ignoring limit after a long cursor must fail this check.
    assert [t['id'] for t in page(cursor=cursor, limit=2, status='FAILED')] == ids[3:5]
    second = page(cursor=cursor, limit=3, status='FAILED')
    assert [t['id'] for t in second] == ids[3:], (cursor, first, second, ids)
    for bad in ['bad', cursor.replace('01-01', '02-31'), cursor + '0']:
        assert f.request(port, '/api/v1/tasks?' + urlencode({'cursor': bad}))[0] == 400
    f.sql("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
          "SELECT gen_random_uuid(),'local','own','rendered','rust' FROM generate_series(1,250)")
    (root / 'history.json').write_text(json.dumps({'fulltitle': '  历史 100%_  ', 'channel': 'author',
                                                  'thumbnail': 'https://example.test/a', 'duration': 42.5}))
    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{old}','metadata_json','history.json')")
    assert page(q=old)[0]['display_title'] is None  # GET must not open the sidecar
    tick('task-summary-tick')
    assert f.sql(f"SELECT author,duration_seconds,thumbnail_url FROM task_media_summary WHERE task_id='{old}'") == 'author|42|https://example.test/a'
    (root / 'history.json').write_text('{}')
    assert page(q='历史 100%_', status='FAILED')[0]['display_title'] == '历史 100%_'
    assert page(q='author', status='RENDERED') == []
    assert len(page(q='%_')) == 1
    for task in ids[:2]:
        f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,external_id) "
              f"VALUES(gen_random_uuid(),'{task}','bilibili','published','BVfixture','BVfixture')")
    assert page(q=ids[0])[0]['status'] == 'FAILED'
    assert f.request(port, '/api/v1/tasks/' + ids[0])[1]['status'] == 'FAILED'
    response = f.request(port, '/api/v1/tasks/' + ids[0] + '/reconcile', 'POST')
    assert response[0] == 200 and response[1]['status'] == 'PUBLISHED', response
    assert page(q=ids[1])[0]['status'] == 'FAILED'
    tick('publish-reconcile-tick')
    assert page(q=ids[1])[0]['status'] == 'PUBLISHED'
    sample = root / 'good.mp4'
    subprocess.run(['ffmpeg', '-nostdin', '-loglevel', 'error', '-f', 'lavfi', '-i',
                    'color=c=blue:s=160x90:r=10', '-t', '1', '-c:v', 'libx264', '-threads', '1',
                    '-pix_fmt', 'yuv420p', str(sample)], check=True)
    entry = media.setup(root, db, port, sample, sample, hashlib.sha256(sample.read_bytes()).hexdigest(),
                        'summary', media.INFO)
    run = media.run_c(entry)
    assert run.returncode == 0, run.stderr
    task = entry['case']['task']
    assert f.sql(f"SELECT title,duration_seconds FROM task_media_summary WHERE task_id='{task}'") == '标题 😀|61'
    assert page(q='标题 😀')[0]['id'] == task
    # Only the current workflow's successful render may supply whitelisted metrics.
    flow, job = uuid4(), uuid4()
    receipt = json.dumps({'render_metrics': {'decode_mode': 'vaapi', 'subtitle_event_cache_states': 8,
                                             'secret': 'hidden', 'encoder': ['bad']}})
    f.sql(f"INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration) "
          f"VALUES('{flow}','{old}','failed',1,'render','{{}}');"
          f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,"
          f"generation,status,result_json,completed_at) VALUES('{job}','fixture:{job}','rust-v2',"
          f"'{flow}','{old}','render',1,'succeeded',{f.literal(receipt)}::jsonb,now())")
    detail = f.request(port, '/api/v1/tasks/' + old)[1]
    assert detail['render_metrics'] == {'decode_mode': 'vaapi', 'subtitle_event_cache_states': 8}, detail
    assert 'render_metrics' not in page(q=old)[0]
    f.sql(f"UPDATE vr2_workflows SET generation=2 WHERE id='{flow}'")
    assert 'render_metrics' not in f.request(port, '/api/v1/tasks/' + old)[1]
    print('PASS: current generation render metrics and field filtering')
    print('PASS: cursor ties, history, metadata backfill, read-only GET, POST/worker reconcile, download summary')


def main():
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            instance = f.start(f.C, root, db)
            try:
                check(root, db, instance[2])
            finally:
                f.stop(instance)
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-f', '-v', f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == '__main__':
    main()
