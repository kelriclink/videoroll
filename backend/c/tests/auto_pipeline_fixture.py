#!/usr/bin/env python3
"""Render/dub receipts -> ordinary worker ticks -> loopback Bili or manual retention."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from threading import Event, Lock, Thread
from http.server import ThreadingHTTPServer
from uuid import uuid4
from bilibili_native_queue_fixture import COOKIE, Platform, f, init, isolated_loopback, js


def run(root, db, binary, s):
    def tick(*mode):
        result = subprocess.run([binary, db, root, str(s.server_port), *mode], capture_output=True,
                                text=True, timeout=40, env={'PATH': os.defpath})
        assert not result.returncode, (result.stderr, s.errors, s.calls, f.sql('select state,last_error from vr2_jobs'))
        return result.stdout.strip()

    media = root / 'sample.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=160x96:rate=10',
                    '-t', '1', '-c:v', 'mpeg4', str(media)], check=True)
    s.media = media.read_bytes()
    s.chunk, s.chunks, s.lock = (len(s.media)+3)//4, 4, Lock()
    for dub, publish, silent in [(False, False, False), (False, True, False), (True, False, False),
                                 (True, True, False), (True, False, True), (True, True, True)]:
        s.mode, s.calls, s.errors, s.attempts, s.part_two = 'youtube', [], [], {}, Event()
        task, flow, job = [str(uuid4()) for _ in range(3)]
        profile = {'auto_dub_p2': dub, 'auto_publish': publish, 'auto_publish_platforms': ['bilibili'],
                   'publish_use_youtube_cover': silent, 'publish_typeid_mode': 'ai_summary', 'publish_title_prefix': '【测试】'}
        dual = dub and not silent
        config = {'legacy_auto_runtime_profile': True, 'youtube_auto_policy_v1': True}
        s.expected_cids = [41001, 41002] if dual else [41001]
        if dual:
            config.update(parallel_youdub=True, dubbing={'enabled': True})
        cursor = 'publish' if dual else 'dubbing'
        key = f'v2/render/{task}/fixture.mp4'
        raw, sub, p2 = f'v2/raw/{task}/raw.mp4', f'v2/sub/{task}/subtitle.srt', f'v2/dubbing/{task}/{job}.mp4'
        for path, kind in [(key, 'video_final')] + ([(p2, 'video_dubbed')] if dual else []):
            (root/path).parent.mkdir(parents=True)
            (root/path).write_bytes(s.media)
        f.sql(f"""DELETE FROM app_settings WHERE key LIKE 'runtime.bilibili.throttle.%';
          INSERT INTO app_settings(key,value_json) VALUES ('subtitle.auto_profile',{js(profile)}),
            ('bilibili.auth',{js({'cookie_enc': 'dbplain:v1:' + COOKIE})}),
            ('publish.review.settings',{js({'enabled': False, 'blocked_words': [], 'ai_rules': ''})}),
            ('bilibili.publish','{{"subtitle_sync_enabled":false,"upload_workers":4}}')
            ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;
          INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,runtime_origin,origin_kind)
            VALUES('{task}','youtube','https://www.youtube.com/watch?v=UIKmSQqp8wY','authorized','rendered','rust','youtube_auto','auto_youtube');
          INSERT INTO youtube_video_meta(task_id,source_id,title,description,webpage_url)
            VALUES('{task}','UIKmSQqp8wY','Original','Fixture summary','https://www.youtube.com/watch?v=UIKmSQqp8wY');
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES('{flow}','{task}',1,'running','{cursor}',{js(config)});
          INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
            VALUES(gen_random_uuid(),'{task}','video_final','{key}','{hashlib.sha256(s.media).hexdigest()}',{len(s.media)});
          INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
            VALUES(gen_random_uuid(),'{flow}','{task}','subtitle',1,'vr2:{flow}:subtitle:1','succeeded',{js({'no_speech': silent})},now()),
            (gen_random_uuid(),'{flow}','{task}','render',1,'vr2:{flow}:render:1','succeeded','{{}}',now());
          INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)
            VALUES('{job}','{flow}','{task}','dubbing',1,'vr2:{flow}:dubbing:1','{{}}',5,'rust-v2');""")
        if dual:
            (root/sub).parent.mkdir(parents=True)
            (root/sub).write_bytes(b'1\n00:00:00,000 --> 00:00:00,500\nfixture\n')
            # Stand in for the external YouDub model and its successful render receipt.
            f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','video_raw','{raw}'),
              (gen_random_uuid(),'{task}','subtitle_srt','{sub}');
              INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
                VALUES(gen_random_uuid(),'{task}','video_dubbed','{p2}','{hashlib.sha256(s.media).hexdigest()}',{len(s.media)});
              UPDATE operation_inbox SET status='succeeded',attempt_count=1,dubbing_source_video_key='{raw}',dubbing_source_srt_key='{sub}',
                dubbing_output_video_key='{p2}',dubbing_model_job_id=gen_random_uuid(),dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id='{job}';
              INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)
                VALUES(gen_random_uuid(),'{flow}','{task}','publish',1,'vr2:{flow}:publish:1','{{}}',1,'rust-v2');""")
        else:
            assert tick('dub') == '1'
            reason = f.sql(f"SELECT result->>'skipped' FROM vr2_jobs WHERE id='{job}'")
            assert reason == ('no credible speech: P2 was not generated' if silent else 'automatic P2 dubbing is disabled')
        state = lambda: f.sql(f"SELECT state,current_stage FROM vr2_workflows WHERE id='{flow}'")
        assert state() == 'running|publish'
        if not publish:
            assert tick('skip') == tick('skip') == '1'
            assert state().startswith('succeeded|'), state()
            assert f.sql(f"SELECT status FROM tasks WHERE id='{task}'") == 'rendered'
            assert f.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == '0' and not s.calls
        else:
            assert tick('skip') == '0'
            detail = lambda: f.sql(f"SELECT state,last_error FROM vr2_jobs WHERE task_id='{task}' AND stage='publish'")
            if silent:
                cover = f'v2/artifacts/{task}/cover.png'
                image = b'\x89PNG\r\n\x1a\nsynthetic'
                (root/cover).parent.mkdir(parents=True)
                (root/cover).write_bytes(image)
                f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
                    VALUES(gen_random_uuid(),'{task}','cover_image','{cover}','{hashlib.sha256(image).hexdigest()}',{len(image)});
                    DELETE FROM app_settings WHERE key='bilibili.auth';
                    UPDATE vr2_workflows SET configuration=configuration-'youtube_auto_policy_v1' WHERE id='{flow}'""")
                assert tick() == '0' and detail() == 'pending|auto_publish_blocked:policy', detail()
                f.sql(f"""UPDATE vr2_workflows SET configuration={js(config)} WHERE id='{flow}';
                    UPDATE youtube_video_meta SET title='' WHERE task_id='{task}';
                    UPDATE operation_inbox SET available_at=now() WHERE workflow_id='{flow}' AND stage='publish'""")
                assert tick() == '0' and detail() == 'pending|auto_publish_blocked:metadata', detail()
                f.sql(f"""UPDATE youtube_video_meta SET title='Original' WHERE task_id='{task}';
                    UPDATE operation_inbox SET available_at=now() WHERE workflow_id='{flow}' AND stage='publish'""")
                assert tick() == '0' and detail() == 'pending|auto_publish_blocked:credential', detail()
                assert not s.calls and f.sql(f"SELECT count(*) FROM publish_batches WHERE task_id='{task}'") == '0'
                f.sql(f"""INSERT INTO app_settings(key,value_json) VALUES ('bilibili.auth',{js({'cookie_enc': 'dbplain:v1:' + COOKIE})});
                    UPDATE operation_inbox SET available_at=now() WHERE workflow_id='{flow}' AND stage='publish'""")
            assert tick() == '1', detail()
            assert not s.calls and f.sql(f"SELECT jsonb_array_length(configuration#>'{{bilibili_direct_v1,parts}}') FROM vr2_workflows WHERE id='{flow}'") == ('2' if dual else '1')
            assert tick() == '1', detail()
            assert state() == 'succeeded|cleanup', (state(), detail(), s.errors, s.calls)
            assert f.sql(f"SELECT p.state,b.state FROM publish_jobs p JOIN publish_batches b ON b.id=p.batch_id WHERE p.task_id='{task}'") == 'published|succeeded'
            assert not s.errors and s.calls.count('cover') == int(silent)
            assert s.calls.count('create') == 1 and s.calls.count('predict') == 1 and tick() == '0'
            assert f.sql(f"""SELECT j.state,e.status,e.available_at>=b.finished_at+interval '24 hours'
                FROM vr2_jobs j JOIN publish_batches b ON b.task_id=j.task_id
                JOIN outbox_events e ON e.operation_key=j.result->>'delegated_to' AND e.aggregate_id=b.id::text
                WHERE j.workflow_id='{flow}' AND j.stage='cleanup' AND e.task_name='rust.publish.cleanup'""") == 'succeeded|native_pending|t'
        assert (root/key).read_bytes() == s.media
        stages = f.sql(f"""SELECT string_agg(stage||':'||state,',' ORDER BY CASE stage WHEN 'dubbing' THEN 1 WHEN 'publish' THEN 2 ELSE 3 END)
            FROM vr2_jobs WHERE workflow_id='{flow}' AND stage IN ('dubbing','publish','cleanup')""")
        assert stages == 'dubbing:succeeded,publish:succeeded,cleanup:succeeded', stages
        final = f.sql(f"SELECT status FROM tasks WHERE id='{task}'")
        assert final == ('published' if publish else 'rendered')
        print('PASS', dub, publish, silent, stages, state(), final, flush=True)


if __name__ == '__main__':
    isolated_loopback()
    with tempfile.TemporaryDirectory(prefix='vr-bili-native-') as tmp, ThreadingHTTPServer(('127.0.0.1', 0), Platform) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            run(Path(tmp), init(Path(tmp)), Path(sys.argv[1]).resolve(strict=True), server)
        finally:
            server.shutdown()
            thread.join()
            if f.created:
                subprocess.run(['docker', 'rm', '-f', f.CONTAINER], stdout=subprocess.DEVNULL, check=True)
