#!/usr/bin/env python3
"""External translation -> parallel YouDub -> P1 copy and P2 atomic settlement."""
import hashlib
import json
from pathlib import Path
import selectors
import subprocess
import tempfile
import threading
import uuid

from subtitle_external_tick import (f, fixture, tick, sql, setting, c_tick, Whisper, TRANSCRIPT,
                                    ThreadingHTTPServer, translation_config, job, render_gate, expire_subtitle_lease)


def resident_once(env):
    with subprocess.Popen([f.C, 'dubbing-worker'], env=env, text=True, stderr=subprocess.PIPE) as worker:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(worker.stderr, selectors.EVENT_READ)
                assert selector.select(30), "worker made no progress"
                line = worker.stderr.readline()
                assert 'dubbing-worker processed=1' in line, line
        finally:
            worker.terminate()
            try:
                worker.wait(timeout=10)
            except subprocess.TimeoutExpired:
                worker.kill()
                raise
        assert worker.returncode == 0, worker.stderr.read()


def video_digest(path):
    return subprocess.check_output(['ffmpeg', '-v', 'error', '-i', path, '-map', '0:v:0', '-c', 'copy',
                                    '-f', 'streamhash', '-hash', 'sha256', '-'], timeout=15)


def run(root, db, server):
    runtime = root / 'mock-youdub-v2'
    runtime.mkdir()
    env = dict(f.env_for(root, db), SUBTITLE_EXTERNAL_WHISPER_API_KEY='test-whisper-key',
               VIDEOROLL_C_ASR_VAD='0', VIDEOROLL_V2_YOUDUB_PYTHON='/usr/bin/python3',
               VIDEOROLL_V2_YOUDUB_BRIDGE=str(f.ROOT / 'backend/c/tests/mock_youdub_bridge.py'),
               VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime))
    setting('subtitle.auto_profile', {'auto_publish': False})
    setting('subtitle.asr', {'default_engine': 'external-whisper', 'default_model': 'large-v3',
                             'external_whisper': {'base_url': f'http://127.0.0.1:{server.server_port}/v1'}})
    setting('workflow.global_pause', {'paused': False})
    media = root / 'media.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=s=320x180:d=3',
                    '-f', 'lavfi', '-i', 'sine=duration=3', '-c:v', 'libx264', '-threads', '1', '-c:a', 'aac',
                    media], check=True, timeout=15)
    cfg = dict(translation_config('mock'), auto_dub_p2=True, render={'soft_sub': True, 'burn_in': False})
    ids = fixture(root, media, config=cfg)
    t, w = ids[:2]
    native = str(uuid.uuid5(uuid.NAMESPACE_OID, 'VideoRoll-v2-YouDub:' + w))
    manifest = runtime / (native + '.json')
    pin = runtime / '.videoroll-source-pins' / manifest.name

    def state():
        return json.loads(sql(f"SELECT jsonb_build_array(state,attempts,result,last_error) FROM vr2_jobs "
                              f"WHERE workflow_id='{w}' AND stage='dubbing'"))

    def dub(expected):
        result = subprocess.run([f.C, 'dubbing-tick', t, w], env=env, timeout=30, text=True, capture_output=True)
        assert (result.returncode, result.stdout.strip()) == (0, expected), (result, state())

    tick(dict(env, VIDEOROLL_V2_YOUDUB_RUNTIME=''), ids, 'idle')
    alias = root / 'runtime-alias'
    alias.symlink_to(runtime, target_is_directory=True)
    tick(dict(env, VIDEOROLL_V2_YOUDUB_RUNTIME=str(alias)), ids, 'idle')
    tick(dict(env, VIDEOROLL_V2_YOUDUB_BRIDGE=''), ids, 'idle')
    for extra in ({'auto_publish': True}, {'dubbing': {'provider': 'other'}}):
        tick(env, fixture(root, media, config={**cfg, **extra}), 'idle')
    assert not server.requests
    server.replies[:] = [(200, TRANSCRIPT)]
    render_gate(w, True)
    try:
        denied = subprocess.run([f.C, 'subtitle-tick', t, w], env=env, timeout=35, text=True, capture_output=True)
        assert denied.returncode != 0 and 'PostgreSQL rejected' in denied.stderr, denied
    finally:
        render_gate(w, False)
    assert job(ids)[:2] == ['running', 1], job(ids)
    assert not sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{w}' AND stage IN ('render','dubbing')")
    assert not sql(f"SELECT id FROM workflow_events WHERE workflow_id='{w}' AND kind='workflow.parallel_dubbing_scheduled'")
    assert sql(f"SELECT current_stage='subtitle' AND NOT configuration ? 'parallel_youdub' FROM vr2_workflows WHERE id='{w}'") == 't'
    assert not sql(f"SELECT id FROM assets WHERE task_id='{t}' AND kind='subtitle_srt'")
    expire_subtitle_lease(ids)
    tick(env, ids, 'worked')
    assert job(ids)[:2] == ['succeeded', 2] and len(server.requests) == 1, job(ids)
    print('PASS unsupported modes idle, dual enqueue rollback and checkpoint retry')
    assert sql(f"SELECT string_agg(stage,',' ORDER BY stage) FROM vr2_jobs WHERE workflow_id='{w}' "
               "AND state='pending'") == 'dubbing,render'
    assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' "
               "AND kind='workflow.parallel_dubbing_scheduled'") == '1'
    dub('handed-off')
    assert state()[:2] == ['pending', 0] and state()[2]['local_render_ready'], state()
    evidence = json.loads(pin.read_text())
    aligned = Path(json.loads(manifest.read_text())['aligned_srt'])
    assert hashlib.sha256(aligned.read_bytes()).hexdigest() == evidence['tts_srt_sha256']
    assert evidence['tts_segments_key'].endswith('/segments.json')
    assert not Path(json.loads(manifest.read_text())['srt']).exists()
    before = manifest.stat().st_mtime_ns, aligned.stat().st_mtime_ns
    dub('idle')
    c_tick(env, {'ids': ids})
    assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{w}'") == 'publish'
    mixed = Path(json.loads(manifest.read_text())['mixed_audio'])
    original = mixed.read_bytes()
    assert state()[2]['local_render_sha256']['mixed'] == hashlib.sha256(original).hexdigest()
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'sine=frequency=320:duration=1',
                    '-c:a', 'aac', '-y', mixed], check=True, timeout=15)
    denied = subprocess.run([f.C, 'dubbing-tick', t, w], env=env, timeout=30, text=True, capture_output=True)
    assert denied.returncode == 1 and 'P2 handoff changed' in denied.stderr, (denied, state())
    assert state()[:2] == ['pending', 1] and state()[2]['local_render_ready'], state()
    assert not sql(f"SELECT id FROM assets WHERE task_id='{t}' AND kind='video_dubbed'")
    assert not list((root / 'v2/dubbing' / t).glob('*.mkv'))
    assert sql(f"SELECT state||':'||current_stage FROM vr2_workflows WHERE id='{w}'") == 'running:publish'
    mixed.write_bytes(original)
    sql(f"UPDATE vr2_jobs SET available_at=now() WHERE workflow_id='{w}' AND stage='dubbing'")
    resident_once(env)
    assert state()[:2] == ['succeeded', 2], state()
    print('PASS replaced audio rejected, atomic cleanup, resident resume and SIGTERM')
    p1 = root / sql(f"SELECT storage_key FROM assets WHERE task_id='{t}' AND kind='video_final'")
    p2 = root / sql(f"SELECT storage_key FROM assets WHERE task_id='{t}' AND kind='video_dubbed'")
    assert p2.suffix == '.mkv' and video_digest(p1) == video_digest(p2), (p1, p2)
    assert (manifest.stat().st_mtime_ns, aligned.stat().st_mtime_ns) == before
    dub('idle')
    assert sql(f"SELECT state||':'||current_stage FROM vr2_workflows WHERE id='{w}'") == 'running:publish'
    assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='publish'") == '1'
    print('PASS auto subtitle -> YouDub, P1 wait, P2 copy, timeline, refund, replay and independent cursor')

    silent = root / 'silent.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-i', media, '-an', '-c:v', 'copy', silent], check=True, timeout=15)
    for source, options, reason in ((media, {}, 'automatic P2 dubbing is disabled'),
                                    (silent, cfg, 'no credible speech: P2 was not generated')):
        ids = fixture(root, source, config=options)
        t, w = ids[:2]
        if source == media:
            server.replies[:] = [(200, TRANSCRIPT)]
        tick(env, ids, 'worked')
        c_tick(env, {'ids': ids})
        assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{w}'") == 'dubbing'
        assert state()[:2] == ['pending', 0], state()
        dub('handed-off')
        assert state()[:3] == ['succeeded', 1, {'skipped': reason}], state()
        dub('idle')
        assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{w}'") == 'publish'
        assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='publish'") == '1'
    assert list(runtime.glob('*.json')) == [manifest]
    print('PASS no inference for disabled and silent media, one publish inbox each')

if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-external-") as temp, ThreadingHTTPServer(
                ("127.0.0.1", 0), Whisper) as server:
            server.requests, server.replies, server.on_request = [], [], None
            server.chat_requests, server.chat_sse, server.chat_fixture = [], False, None
            server.index_requests = []
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                run(Path(temp), f.initialize(), server)
            finally:
                server.shutdown()
                worker.join()
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
