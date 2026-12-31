#!/usr/bin/env python3
"""Offline translation checkpoint identity against loopback providers and disposable PG18."""
import json
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer

import subtitle_external_tick as tick


def run(root, db, server):
    env = dict(tick.f.env_for(root, db), SUBTITLE_EXTERNAL_WHISPER_API_KEY='test-whisper-key', VIDEOROLL_C_ASR_VAD='0')
    base = f'http://127.0.0.1:{server.server_port}/v1'
    tick.setting('subtitle.auto_profile', {'auto_dub_p2': False, 'auto_publish': False})
    tick.setting('subtitle.asr', {'default_engine': 'external-whisper', 'default_model': 'large-v3',
                                  'external_whisper': {'base_url': base}})
    tick.setting('workflow.global_pause', {'paused': False})
    audio = root / 'translation.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=s=320x180:d=14',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:duration=14', '-c:a', 'aac', '-shortest',
                    '-c:v', 'libx264', '-threads', '1', str(audio)], check=True, timeout=30)
    cfg = tick.translation_config('openai', translate_batch_size=8, translate_parallelism=1,
                                  translate_model_provider_id='fixture', translate_model_id='fixture-model')

    def trial(effort):
        tick.setting('subtitle.model_providers', {'providers': [{
            'id': 'fixture', 'name': 'fixture', 'api_type': 'openai', 'base_url': base,
            'api_key_enc': 'dbplain:v1:fixture-key', 'max_retries': 1,
            'models': [{'id': 'fixture-model', 'openai_reasoning_effort': effort, 'max_output_tokens': 512}],
        }]})
        ids = tick.fixture(root, audio, config=cfg)
        server.replies[:] = [(200, tick.TRANSLATION_TRANSCRIPT)]
        server.chat_requests.clear()
        tick.tick(env, ids, 'worked')
        assert tick.job(ids)[0] == 'succeeded', tick.job(ids)
        body = server.chat_requests[0][2]
        path = tick.subtitle_dir(root, ids) / 'work/translation-00000.json'
        return json.loads(path.read_text())['fingerprint'], {k: body[k] for k in
            ('temperature', 'max_tokens', 'reasoning_effort', 'max_completion_tokens') if k in body}

    normal = trial('default')
    assert normal == trial('default')
    high = trial('high')
    print(normal, high, 'checkpoint equal =', int(normal[0] == high[0]), 'wire equal =', int(normal[1] == high[1]))
    assert normal[1] == {'temperature': 0.2, 'max_tokens': 512}
    assert high[1] == {'reasoning_effort': 'high', 'max_completion_tokens': 512}
    assert normal[0] != high[0]


if __name__ == '__main__':
    try:
        with tempfile.TemporaryDirectory() as temp, ThreadingHTTPServer(('127.0.0.1', 0), tick.Whisper) as server:
            server.requests, server.replies, server.on_request = [], [], None
            server.chat_requests, server.chat_sse, server.chat_fixture = [], False, None
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                run(Path(temp), tick.f.initialize(), server)
            finally:
                server.shutdown()
                worker.join()
    finally:
        if tick.f.created:
            subprocess.run(['docker', 'rm', '-f', '-v', tick.f.CONTAINER], check=True)
