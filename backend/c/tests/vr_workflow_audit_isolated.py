"""unshare -n -- python3 vr_workflow_audit_isolated.py "$(readlink /proc/self/ns/net)" /path/to/videoroll-c"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


def check(f, binary):
    t, w, r, a, x, y = [str(uuid.uuid4()) for _ in range(6)]
    sha = hashlib.sha256(b'good').hexdigest()
    media = f.root / 'render.mp4'
    media.write_bytes(b'evil')
    f.sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES ('{t}','local','own','rendered','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES
          ('{w}','{t}',1,'running','publish','{{"parallel_youdub":true,"auto_publish":false}}'),
          ('{x}','{t}',2,'running','render','{{}}'), ('{y}','{t}',3,'running','download','{{}}');
        INSERT INTO operation_inbox(id,task_id,workflow_id,generation,stage,status,operation_key,
                                    request_json,attempt_count,max_attempts,runtime_engine)
          SELECT id,'{t}',wid,g,stage,st,'vr2:'||wid||':'||stage||':'||g,'{{}}',n,m,'rust-v2'
          FROM (VALUES (gen_random_uuid(),'{w}'::uuid,1,'render','succeeded',1,3),
                       (gen_random_uuid(),'{w}',1,'dubbing','failed',2,2),
                       (gen_random_uuid(),'{w}',1,'publish','pending',0,1),
                       ('{r}','{x}',2,'render','awaiting',1,3),
                       (gen_random_uuid(),'{y}',3,'download','retry',8,8)) q(id,wid,g,stage,st,n,m);
        INSERT INTO assets(id,task_id,kind,storage_key,size_bytes,sha256)
          VALUES ('{a}','{t}','video_final','render.mp4',4,'{sha}');
        INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,uploaded_asset_id)
          VALUES (gen_random_uuid(),'{r}','{t}','{x}','completed','{a}');
        INSERT INTO app_settings(key,value_json,updated_at)
          VALUES ('runtime:dubbing:test','{{"state":"idle","ttl_seconds":15}}',now()-interval '30 seconds');
        INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status)
          VALUES (gen_random_uuid(),'publish.cleanup','publish_batch','{t}','rust.publish.cleanup','missing','native_pending');
    """)
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_STORAGE_ROOT=str(f.root))

    def audit():
        output = subprocess.check_output([binary, 'workflow-audit', '--consumers', 'download,dubbing'],
                                         env=env, timeout=15)
        return {v['category']: v for v in json.loads(output)['findings']}

    before = f.snapshot()
    items = audit()
    print(json.dumps(items, sort_keys=True))
    assert set(items) == {'running_no_claimable', 'retry_exhausted', 'pending_no_consumer',
                          'completed_file_mismatch', 'awaiting_external_finished',
                          'publish_parallel_dubbing_failed', 'worker_no_heartbeat', 'outbox_unconsumable'}
    assert items['completed_file_mismatch']['detail'] == 'sha256_mismatch'
    assert items['publish_parallel_dubbing_failed']['detail'] == 'skip_dependencies_met'
    assert before == f.snapshot() and media.read_bytes() == b'evil'
    media.write_bytes(b'good')
    f.sql("UPDATE app_settings SET updated_at=now() WHERE key='runtime:dubbing:test'")
    assert not {'worker_no_heartbeat', 'completed_file_mismatch'}.intersection(audit())


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as td:
        env = {'PATH': PATH, 'LC_ALL': 'C', 'HOME': td}
        namespace_check(env, sys.argv[1])
        f = Fixture(Path(td), env)
        try:
            f.init()
            check(f, sys.argv[2])
        finally:
            f.close()
