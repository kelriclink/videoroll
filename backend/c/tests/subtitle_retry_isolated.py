"""Offline PG18 + loopback regression. From repo root with build/videoroll-c:
env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="$PWD" unshare -n -- python3 -Bu \
  backend/c/tests/subtitle_retry_isolated.py "$(readlink /proc/self/ns/net)"
"""
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import ThreadingHTTPServer
from pathlib import Path

D = Path.cwd()
os.environ.update(VIDEOROLL_C_TEST_BINARY=str(D / 'build/videoroll-c'), VIDEOROLL_RUST_TEST_BINARY='/bin/false')
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
import source_recovery_differential as api


def run(f, s, root):
    api.CONTAINER = f.container
    api.sql = f.sql
    import subtitle_external_tick as t

    env = dict(api.env_for(root, f.db), SUBTITLE_EXTERNAL_WHISPER_API_KEY='test-whisper-key', VIDEOROLL_C_ASR_VAD='0')
    url = f'http://127.0.0.1:{s.server_port}/v1'
    sql = f.sql

    def setting(key, value):
        sql(f"INSERT INTO app_settings(key,value_json) VALUES('{key}',{api.literal(json.dumps(value))}) "
            "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")

    setting('subtitle.auto_profile', dict(auto_publish=False, auto_dub_p2=False))
    setting('workflow.global_pause', dict(paused=False))
    setting('subtitle.asr', dict(default_engine='external-whisper', default_model='large-v3',
                                 external_whisper=dict(base_url=url)))
    models = [dict(id=m, context_window=32768, max_output_tokens=1024) for m in ('fixture-model', 'second')]
    provider = dict(id='fixture', name='fixture', api_type='openai', base_url=url,
                    api_key_enc='dbplain:v1:fixture-key', max_retries=2, models=models)
    setting('subtitle.model_providers', dict(providers=[provider]))
    audio = root / 'sample.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'color=s=320x180:r=5:d=14',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:duration=14', '-c:a', 'aac', '-shortest',
                    '-c:v', 'libx264', '-threads', '1', str(audio)], check=True, timeout=35)

    def create(model='fixture-model', **opts):
        config = t.translation_config('openai', translate_enable_summary=False, translate_parallelism=2,
                                      translate_batch_size=50, translate_model_provider_id='fixture',
                                      translate_model_id=model, **opts)
        return t.fixture(root, audio, config=config)

    scripted = []
    retry_header = True
    calls = []

    def reply(body, rows):
        calls.append(len(rows))
        if scripted:
            return scripted.pop(0), {'error': 'fixture transient'}
        if code != 200:
            return code, {'error': 'fixture offline'}
        return 200,{'choices':[{'message':{'content':'{"invalid":true}'}}],
                    'usage':{'prompt_tokens':20,'completion_tokens':10,'total_tokens':30}}

    s.chat_fixture = reply
    original = t.Whisper.end_headers

    def headers(self):
        if retry_header and self.path=='/v1/chat/completions' and code in (429,503,504):
            self.send_header('Retry-After','120')
        original(self)

    t.Whisper.end_headers = headers

    def execute(ids, expected, asr=200):
        calls.clear()
        s.requests.clear()
        s.replies[:] = [(asr, t.TRANSLATION_TRANSCRIPT)]
        t.tick(env, ids, 'worked')
        state = t.job(ids)
        print(code, state[:2], state[3], calls)
        assert calls == expected, (state, calls, expected)
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=='false'
        return state

    def expire_gates():
        sql("UPDATE app_settings SET value_json='{}' WHERE key LIKE 'runtime.subtitle.cooldown.%'")

    for code in (429,503,504):
        ids = create()
        state = execute(ids, [4])
        assert state[:2]==['pending',0] and str(code) in state[3]
        delay=int(sql(f"SELECT ceil(extract(epoch from available_at-now())) FROM vr2_jobs WHERE id='{ids[2]}'"))
        print('seconds until retry',delay)
        assert 115<=delay<=121
        assert execute(create(),[])[:2]==['pending',0]
        if code==429:
            assert execute(create('second'),[4])[:2]==['pending',0]
        else:
            assert execute(create('second'),[])[:2]==['pending',0]
        if code!=504:
            expire_gates()
    assert execute(t.fixture(root,audio),[])[0]=='succeeded' and len(s.requests)==1
    expire_gates()
    retry_header = False
    for code in (503, 504):
        assert execute(create(), [4])[:2] == ['pending', 0]
        expire_gates()
    code = 500
    execute(create(),[4,4])  # legacy provider counts attempts
    setting('subtitle.translate',dict(default_max_retries=0))
    execute(create(),[4])
    execute(create(translate_max_retries=2),[4,4,4])
    setting('subtitle.translate',dict(default_max_retries=2))
    execute(create(translate_max_retries=0),[4])
    execute(create(),[4,4,4])
    # Two retries total, not two fresh retries after each shrink.
    scripted[:] = [500, 413, 500, 500]
    execute(create(), [4, 4, 2, 2])
    assert not scripted
    code = 401
    execute(create(),[4])
    code = 413
    execute(create(),[4,2,1])
    code = 200
    ids = create()
    assert execute(ids,[4])[:2]==['pending',1]
    detail = json.loads(sql(f"SELECT error_message FROM ai_usage_events WHERE task_id='{ids[0]}' "
                            "AND operation='subtitle_translate' AND NOT success AND total_tokens=30"))
    print('invalid usage',detail)
    assert detail==dict(transport_success=True,response_valid=True,translation_valid=False,
                        failure_reason='InvalidTranslation',retry_required=True)
    assert execute(t.fixture(root,audio),[],503)[:2]==['pending',0]
    assert execute(t.fixture(root,audio),[])[:2]==['pending',0] and not s.requests
    print('PASS subtitle retry isolation')

if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=D) as td:
        env = {'PATH': PATH, 'HOME': td, 'LC_ALL': 'C'}
        namespace_check(env, sys.argv[1])
        fixture = Fixture(Path(td), env)
        api.sql = fixture.sql
        import subtitle_external_tick as tick
        with ThreadingHTTPServer(('127.0.0.1', 0), tick.Whisper) as server:
            server.requests, server.replies, server.chat_requests = [], [], []
            server.on_request = None
            server.chat_sse = False
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                fixture.init()
                run(fixture, server, Path(td))
            finally:
                server.shutdown()
                thread.join()
                fixture.close()
