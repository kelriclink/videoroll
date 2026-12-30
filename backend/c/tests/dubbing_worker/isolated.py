#!/usr/bin/env python3
"""From the repository root, with the pgvector/pgvector:pg18 image cached locally

cmake -S backend/c/tests/dubbing_worker -B /tmp/vr-task13-build
cmake --build /tmp/vr-task13-build --target dubbing_worker_test -j4
unshare --net python3 -B backend/c/tests/dubbing_worker/isolated.py /tmp/vr-task13-build/dubbing_worker_test
"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from uuid import NAMESPACE_OID, uuid5

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import manual_dubbing_completion_differential as manual

BRIDGE = HERE.parents[3] / 'rust/tests/mock_youdub_bridge.py'
SRT = '1\n00:00:00,000 --> 00:00:01,000\n配音测试\n\n'.encode()


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(root, pg, binary):
    runtime, store = root / 'mock-youdub-v2', root / 'storage'
    runtime.mkdir()
    store.mkdir()
    env = dict(pg.env, DUB_FIXTURE_DB=pg.db, DUB_RUNTIME=str(runtime),
               DUB_STORAGE=str(store), DUB_BRIDGE=str(BRIDGE), VIDEOROLL_V2_YOUDUB_AUDIO_ONLY="1")
    sql = pg.sql
    media = root / 'video.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'color=c=blue:s=160x120:r=25:d=2',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:duration=2', '-c:v', 'mpeg4', '-c:a', 'aac',
                    str(media)], check=True, env=pg.env, timeout=20)
    sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',"
        "'{\"auto_dub_p2\":true}',1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")

    def call(action, arg='', fail=False, bridge=BRIDGE):
        result = subprocess.run([binary, action, t, w, arg], env=dict(env, DUB_BRIDGE=str(bridge)),
                                timeout=35, capture_output=True, text=True)
        assert 'Sanitizer' not in result.stderr and 'runtime error:' not in result.stderr, result.stderr
        assert result.returncode == int(fail), (result, state() if w else None)
        return result.stderr if fail else result.stdout.strip()

    def seed(auto=False, legacy=False):
        nonlocal t, w, j, native, ticket, manifest, pin, raw, sub, folder
        item = manual.seed({'render': {'soft_sub': True, 'burn_in': False, 'video_crf': 21}})
        t, w = item['t'], ''
        raw = item['payload']['subtitle_video_key']
        sub = f'v2/subtitles/{t}/source.srt'
        for key, kind, data in [(raw, 'video_raw', media.read_bytes()), (sub, 'subtitle_srt', SRT)]:
            path = store / key
            path.parent.mkdir(parents=True)
            path.write_bytes(data)
            sql(f"UPDATE assets SET storage_key='{key}',sha256='{digest(path)}',size_bytes={len(data)} "
                f"WHERE task_id='{t}' AND kind='{kind}'")
        if auto:
            sql(f"UPDATE tasks SET source_type='youtube',runtime_origin='youtube_auto' WHERE id='{t}'")
            j = json.loads(call('auto'))['dubbing_job_id']
            assert json.loads(call('auto'))['dubbing_job_id'] == j
        else:
            payload = json.dumps(item['payload'])
            j = json.loads(call('manual', payload))['job_id']
            assert json.loads(call('manual', payload))['job_id'] == j
        w = sql(f"SELECT workflow_id FROM vr2_jobs WHERE id='{j}'")
        native = str(uuid5(NAMESPACE_OID, 'VideoRoll-v2-YouDub:' + w))
        ticket = str(uuid5(NAMESPACE_OID, 'VideoRoll-v2-remote-render:' + j))
        manifest = runtime / (native + '.json')
        pin = runtime / '.videoroll-source-pins' / manifest.name
        folder = store / 'v2/dubbing' / t / j
        if legacy:
            pin.parent.mkdir(exist_ok=True)
            pin.write_text(json.dumps(dict(schema=1, native_id=native, video_key=raw, srt_key=sub,
                                           video_sha256=digest(store / raw), srt_sha256=digest(store / sub))))

    def state():
        return json.loads(sql(f"SELECT jsonb_build_array(state,attempts,external_ticket,lease_token,lease_until,result,last_error) "
                              f"FROM vr2_jobs WHERE id='{j}'"))

    def counts():
        return json.loads(sql(f"""SELECT jsonb_build_array(
            (SELECT count(*) FROM assets WHERE task_id='{t}' AND kind='dubbing_audio'),
            (SELECT count(*) FROM storage_object_refs WHERE owner_id='{w}'),
            (SELECT count(*) FROM render_executions WHERE job_id='{j}'),
            (SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.awaiting'),
            (SELECT count(*) FROM storage_objects WHERE storage_key LIKE 'v2/dubbing/{t}/%'),
            (SELECT count(*) FROM vr2_dubbing_runs WHERE job_id='{j}'))"""))

    def verify_remote(attempts):
        assert state()[:5] == ['awaiting', attempts, ticket, None, None], state()
        assert counts() == [2, 6, 1, 1, 4, 0], counts()
        spec = json.loads(sql(f"SELECT render_spec FROM render_executions WHERE job_id='{j}' AND id='{ticket}' "
                              "AND state='queued' AND attempt=0 AND mode='dub_burn_in' AND runtime_engine='rust-v2'"))
        assert spec['task_id'] == t and spec['render_job_id'] == j and spec['schema_version'] == 1
        req = spec['request']
        assert req['dubbing_model_job_id'] == native and req['input_key'] == raw
        assert req['dubbing_source_srt_key'] == sub and req['dubbing_source_srt_sha256'] == digest(store / sub)
        assert req['voice_sha256'] == digest(store / req['voice_key'])
        assert req['render']['burn_in'] and not req['render']['soft_sub'] and req['render']['video_crf'] == 21
        assert [a['role'] for a in spec['artifacts']] == ['input', 'audio', 'ass', 'srt']
        for a in spec['artifacts']:
            key = req[a['role'] + '_key']
            path = store / key
            assert a == dict(role=a['role'], storage_key=key, sha256=digest(path), size_bytes=path.stat().st_size,
                             download_url=f"/render-workers/v1/executions/{ticket}/artifacts/{a['role']}")
        for role, codec in [('audio_key', 'aac'), ('voice_key', 'pcm_s16le')]:
            probe = json.loads(subprocess.check_output([
                'ffprobe', '-v', 'error', '-show_entries', 'stream=codec_name:format=duration',
                '-of', 'json', store / req[role]], timeout=10, env=pg.env))
            assert probe['streams'] == [{'codec_name': codec}] and abs(float(probe['format']['duration']) - 1) < .05
        assert (folder / 'aligned.srt').read_bytes() == SRT
        assert '配音测试' in (folder / 'aligned-layout-v2.ass').read_text()
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{t}' AND kind IN ('subtitle_srt','subtitle_ass')") == '1'
        assert sql(f"SELECT count(*) FROM storage_object_refs r JOIN storage_objects o USING(storage_key) "
                   f"WHERE r.owner_id='{w}' AND o.state='live' AND o.retain_until>now()+interval '47 hours'") == '6'
        assert call('tick') == 'idle'
        return spec

    t = w = j = native = ticket = manifest = pin = raw = sub = folder = None
    seed()
    assert call('tick') == 'handed_off'
    assert state()[:5] == ['pending', 0, None, None, None], state()
    assert state()[5]['local_render_ready'] and state()[5]['estimated_render_seconds'] == 1
    assert json.loads(pin.read_text())['local_render_profile']['soft_sub']
    assert call('tick') == 'idle' and counts() == [0] * 6
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.local_render_ready'") == '1'
    print('PASS manual admission, duplicate request, local continuation, attempt refund', flush=True)

    seed(auto=True, legacy=True)
    sql("""CREATE FUNCTION reject_p2() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'injected P2 dispatch failure'; END $$;
        CREATE TRIGGER reject_p2 BEFORE INSERT ON render_executions FOR EACH ROW EXECUTE FUNCTION reject_p2()""")
    call('tick', fail=True)
    sql('DROP TRIGGER reject_p2 ON render_executions; DROP FUNCTION reject_p2()')
    assert state()[:5] == ['pending', 1, None, None, None], state()
    assert sql(f"SELECT available_at>now() FROM vr2_jobs WHERE id='{j}'") == 't'
    assert counts() == [0] * 6 and folder.exists() and not list(folder.iterdir()), (counts(), state())
    assert call('tick') == 'idle'
    mtime = manifest.stat().st_mtime_ns
    sql(f"UPDATE vr2_jobs SET available_at=now() WHERE id='{j}'")
    assert call('tick') == 'handed_off' and manifest.stat().st_mtime_ns == mtime
    spec = verify_remote(2)
    print('PASS automatic admission, enqueue rollback, completed audio reuse, remote receipt', flush=True)

    sql(f"""UPDATE tasks SET status='failed',error_code='V2_REMOTE_RENDER_FAILED' WHERE id='{t}';
        UPDATE vr2_workflows SET state='failed' WHERE id='{w}'; UPDATE vr2_jobs SET state='failed' WHERE id='{j}';
        UPDATE render_executions SET state='failed',attempt=3 WHERE job_id='{j}'""")
    audio = store / spec['request']['audio_key']
    original = audio.read_bytes()
    audio.write_bytes(original + b'changed')
    assert '409' in call('retry', j, fail=True) and state()[0] == 'failed'
    audio.write_bytes(original)
    for _ in range(2):
        assert json.loads(call('retry', j)) == {'job_id': j, 'status': 'awaiting'}
    assert verify_remote(2) == spec and manifest.stat().st_mtime_ns == mtime
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='render.p2_requeued'") == '1'
    print('PASS render-only retry, replay, no duplicate evidence or execution', flush=True)

    # Simulate the Rust crash window between enqueue and scheduler.complete.
    # An earlier frozen profile remains authoritative, even after settings change.
    sql(f"""DELETE FROM workflow_events WHERE job_id='{j}' AND kind='job.awaiting';
        UPDATE vr2_jobs SET state='running',external_ticket=NULL,lease_token=gen_random_uuid(),
            lease_until=now()-interval '1 second' WHERE id='{j}';
        UPDATE vr2_workflows SET configuration=jsonb_set(configuration,'{{render,video_crf}}','32') WHERE id='{w}'""")
    assert call('tick') == 'handed_off'
    assert verify_remote(3) == spec and manifest.stat().st_mtime_ns == mtime
    print('PASS expired lease after queued dispatch, frozen profile and original execution reused', flush=True)

    slow = root / 'slow.py'
    slow.write_text(f"""import json, os, sys, time
from pathlib import Path
root = Path(os.environ['VIDEOROLL_YOUDUB_RUNTIME'])
path = root / (sys.argv[-1] + '.json')
if sys.argv[1] == '--run':
    data = json.loads(path.read_text())
    data['status'] = 'running'
    path.write_text(json.dumps(data))
    time.sleep(25)
elif sys.argv[1] == '--status' and path.exists():
    print(json.dumps(dict(status='running', current_stage='tts',
          stages=[dict(name='tts', progress=50, status='running')])))
else:
    os.execv(sys.executable, [sys.executable, {str(BRIDGE)!r}, *sys.argv[1:]])
""")
    for action in ('pause', 'cancel', 'replace'):
        seed(legacy=True)
        with subprocess.Popen([binary, 'tick', t, w, ''], env=dict(env, DUB_BRIDGE=str(slow)),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
            try:
                deadline = time.monotonic() + 12
                while time.monotonic() < deadline:
                    live = state()
                    if live[5] and 'dubbing_progress' in live[5]:
                        break
                    assert proc.poll() is None, proc.communicate()
                    time.sleep(.2)
                progress = live[5]['dubbing_progress']
                assert (progress['phase'], progress['progress'], progress['attempt']) == ('synthesizing', 48, 1), live
                assert call('tick') == 'idle'
                if action != 'replace':
                    call(action, j)
                    _, err = proc.communicate(timeout=6)
                    assert proc.returncode == 1 and 'lease lost' in err, err
                    expected = 'paused' if action == 'pause' else 'canceled'
                    assert sql(f"SELECT state FROM vr2_workflows WHERE id='{w}'") == expected
                    assert call('tick') == 'idle' and counts() == [0] * 6
                    if action == 'cancel':
                        assert state()[:5] == ['canceled', 1, None, None, None]
                    continue
                time.sleep(1.3)
                beat = state()
                assert beat[3] == live[3] and beat[4] > live[4], (live, beat)
                sql(f"UPDATE vr2_jobs SET lease_token=gen_random_uuid() WHERE id='{j}'")
                replacement = state()
                _, err = proc.communicate(timeout=6)
                assert proc.returncode == 1 and 'lease lost' in err, err
                assert state() == replacement and counts() == [0] * 6
            finally:
                if proc.poll() is None:
                    sql(f"UPDATE vr2_jobs SET lease_until=now() WHERE id='{j}'")
                    proc.wait(timeout=8)
    assert json.loads(manifest.read_text())['status'] == 'running'
    sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{j}'")
    assert call('tick') == 'handed_off'
    verify_remote(2)
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.failed_attempt'") == '0'
    print('PASS pause, cancel, heartbeat, progress, exclusive claim, token loss, interrupted engine recovery', flush=True)

    # A wrong exit-44 diagnostic is a bridge fault. It cannot grant creation.
    seed()
    bad = root / 'bad.py'
    bad.write_text("""import sys
if sys.argv[1] == '--status':
    print('not an explicit missing task', file=sys.stderr)
    sys.exit(44)
print('{}')
""")
    assert 'exited with 44' in call('tick', fail=True, bridge=bad)
    assert not pin.exists() and not manifest.exists() and state()[0] == 'pending'
    assert counts() == [0] * 6
    print('PASS ambiguous engine error cannot create a new task', flush=True)

    seed(legacy=True)
    fake = runtime / 'video-as-audio.m4a'
    fake.write_bytes(media.read_bytes())
    for source, diagnostic in [(media, 'outside runtime'), (fake, 'invalid YouDub audio')]:
        manifest.write_text(json.dumps(dict(status='succeeded', audio_only=True, mixed_audio=str(source))))
        assert diagnostic in call('tick', fail=True)
        assert not folder.exists() or not list(folder.iterdir())
        assert counts() == [0] * 6
        sql(f"UPDATE vr2_jobs SET available_at=now() WHERE id='{j}'")
    print('PASS out-of-runtime path and video disguised as audio rejected', flush=True)

    # Rust scheduler: backlog < max(4, 2 * render_slots). Reuse earlier ready
    # jobs, then fill the remaining slots through normal mock inference.
    env['VIDEOROLL_V2_RENDER_SLOTS'] = '1'

    def backlog():
        return int(sql("""SELECT count(*) FROM vr2_jobs x JOIN vr2_workflows f ON f.id=x.workflow_id
            WHERE x.stage='dubbing' AND x.state IN ('pending','running') AND f.state='running'
            AND f.generation=x.generation AND x.result->'local_render_ready'='true'::jsonb"""))

    def claims():
        return int(sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.claimed'"))

    waiting = backlog()
    assert waiting < 4, waiting
    for _ in range(4 - waiting):
        seed()
        assert call('tick') == 'handed_off' and state()[5]['local_render_ready']
    assert backlog() == 4
    release = w
    seed()
    before = state()
    assert before[:5] == ['pending', 0, None, None, None] and not (before[5] or {}).get('local_render_ready')
    assert call('tick') == 'idle' and state() == before and claims() == 0, state()
    assert not pin.exists() and not manifest.exists()
    sql(f"UPDATE vr2_workflows SET state='paused' WHERE id='{release}'")
    assert backlog() == 3
    assert call('tick') == 'handed_off' and claims() == 1, state()
    assert state()[:5] == ['pending', 0, None, None, None] and state()[5]['local_render_ready']
    assert backlog() == 4
    print('PASS one render slot: four ready jobs block inference without a claim; three allow it', flush=True)


def main():
    binary = Path(sys.argv[1]).resolve(strict=True)
    assert BRIDGE.is_file() and len(subprocess.check_output(['ip', '-o', 'link', 'show']).splitlines()) == 1
    with tempfile.TemporaryDirectory(prefix='vr-dub-tick-', dir='/tmp') as tmp:
        root = Path(tmp)
        pg = manual.StartupOwnedPG(root, {'PATH': manual.PATH, 'HOME': tmp, 'LC_ALL': 'C'})
        manual.base.fixture = pg
        try:
            pg.init()
            run(root, pg, binary)
        finally:
            pg.close()


if __name__ == '__main__':
    main()
