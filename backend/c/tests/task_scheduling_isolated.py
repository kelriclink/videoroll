#!/usr/bin/env python3
"""Read-only task scheduling diagnostics against a disposable PG18 and real C API."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')
import source_recovery_differential as f


def check(root, port):
    task, flow, job = uuid4(), uuid4(), uuid4()
    path = f'/api/v1/tasks/{task}'

    def inspect():
        status, data = f.request(port, path)
        assert status == 200, data
        assert 'secret' not in json.dumps(data['scheduling'])
        return data['scheduling']

    def configure(**cfg):
        f.sql(f"UPDATE vr2_workflows SET configuration={f.literal(json.dumps(cfg))}::jsonb WHERE id='{flow}'")

    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,runtime_origin)
        VALUES('{task}','youtube','own','rendered','rust','youtube_auto');
        INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration)
        VALUES('{flow}','{task}','running',1,'dubbing','{{}}');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,generation,
                                    status,max_attempts,available_at,request_json)
        VALUES(gen_random_uuid(),'vr2:{flow}:render:1','rust-v2','{flow}','{task}','render',1,'succeeded',5,now(),'{{}}'),
              ('{job}','vr2:{flow}:dubbing:1','rust-v2','{flow}','{task}','dubbing',1,'pending',5,now()-interval '12 minutes','{{}}')""")
    configure(auto_dub_p2=False, auto_publish=True)
    diag = inspect()
    assert 720 <= diag['wait_seconds'] < 780 and diag['available_consumers'] == 0, diag
    assert diag['consumer'] == 'dubbing_skip' and '本机消费者' in diag['blocking_reason'], diag
    print('No worker:', diag)

    # A live argv[1]/pid fixture only. No worker may mutate the test queue.
    role = 'dubbing-worker'
    (root / role).write_text('read line\n')
    directory = root / f'videoroll-c-{role}'
    directory.mkdir()
    with subprocess.Popen(['sh', role], cwd=root, stdin=subprocess.PIPE) as process:
        (directory / 'pid').write_text(str(process.pid))
        diag = inspect()
        assert diag['blocking_reason'] is None and diag['available_consumers'] == 1, diag
        print('P2 off + auto publish on:', diag)
        configure(auto_dub_p2=False, parallel_youdub=True, auto_publish=True)
        diag = inspect()
        assert '并行 YouDub' in diag['blocking_reason'] and diag['available_consumers'] == 1, diag
        print('Worker present but not eligible:', diag)
        configure(auto_dub_p2=True, parallel_youdub=True, auto_publish=True)
        assert 'SRT' in inspect()['blocking_reason']
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','subtitle_srt','v2/subtitles/{task}/x.srt')")
        assert '推理心跳' in inspect()['blocking_reason']
        f.sql("""INSERT INTO app_settings(key,value_json,updated_at) VALUES('runtime:dubbing:x',
              '{"worker_id":"x","role":"dubbing-worker","state":"idle","last_successful_poll_at":"now","last_heartbeat_at":"now"}',now())""")
        diag = inspect()
        assert diag['consumer'] == 'youdub' and diag['available_consumers'] == 1 and diag['blocking_reason'] is None, diag
        f.sql("UPDATE app_settings SET updated_at=now()-interval '20 seconds' WHERE key='runtime:dubbing:x'")
        assert inspect()['available_consumers'] == 0
    configure(auto_dub_p2=False, auto_publish=True)
    assert inspect()['available_consumers'] == 0  # stale PID
    assert f.sql(f"SELECT status,attempt_count,last_error FROM operation_inbox WHERE id='{job}'") == 'pending|0|'

    f.sql(f"UPDATE vr2_workflows SET current_stage='publish' WHERE id='{flow}';"
          f"UPDATE operation_inbox SET stage='publish',operation_key='vr2:{flow}:publish:1',max_attempts=1 WHERE id='{job}'")
    configure(auto_publish=True, auto_publish_platforms=['douyin'])
    diag = inspect()
    assert '单独发布到 B 站' in diag['blocking_reason'], diag
    print('Unsupported platform:', diag)
    configure(auto_publish=True, auto_publish_platforms=['bilibili'], legacy_auto_runtime_profile=True)
    assert '历史任务' in inspect()['blocking_reason']
    configure(auto_publish=True, auto_publish_platforms=['bilibili'], legacy_auto_runtime_profile=True, youtube_auto_policy_v1=True)
    for code, label in [('credential', '账号凭证'), ('policy', '历史任务'), ('history', '重复投稿'), ('metadata', '元数据')]:
        f.sql(f"UPDATE operation_inbox SET last_error='auto_publish_blocked:{code}' WHERE id='{job}'")
        assert label in inspect()['blocking_reason']
    f.sql(f"UPDATE operation_inbox SET last_error='auto_publish_blocked:secret' WHERE id='{job}'")
    assert '本机消费者' in inspect()['blocking_reason']
    f.sql(f"UPDATE vr2_workflows SET current_stage='subtitle' WHERE id='{flow}';"
          f"UPDATE operation_inbox SET stage='subtitle',status='running',lease_until=now()-interval '1 minute' WHERE id='{job}'")
    diag = inspect()
    assert diag['state'] == 'expired' and '租约' in diag['blocking_reason'], diag
    print('Expired lease:', diag)
    f.sql(f"UPDATE operation_inbox SET lease_until=now()+interval '1 minute' WHERE id='{job}'")
    assert inspect()['blocking_reason'] is None
    f.sql(f"UPDATE vr2_workflows SET state='failed' WHERE id='{flow}'")
    assert 'scheduling' not in f.request(port, path)[1]
    print('PASS: scheduling diagnostics, live/expired evidence, read-only projection, safe errors')


if __name__ == '__main__':
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            instance = f.start(f.C, root, db, extra_env={'VIDEOROLL_C_WORKER_PID_ROOT': tmp})
            try:
                check(root, instance[2])
            finally:
                f.stop(instance)
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-fv', f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
