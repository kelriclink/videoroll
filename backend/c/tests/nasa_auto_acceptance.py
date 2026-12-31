#!/usr/bin/env python3
"""NASA replay: isolated PG18, real OpenVINO/VAAPI, no platform credentials."""
import argparse
from contextlib import contextmanager
import hashlib
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import pwd
import re
import shutil
import signal
import socket
import socketserver
import subprocess as sp
import sys
import tempfile
import threading
import time
import uuid

from knowledge_canonical_get_differential import API_HEADER, Fixture, PATH, namespace_check

SILENT = 'UIKmSQqp8wY'
VOICE = 'mrqXTHiphn0'
MODEL = 'gpt-6-luna'
PROVIDER = 'migrated-openai-20261028'
HOST = 'ai.linvk.com'
CHAT = '/v1/chat/completions'
PROFILE = 'subtitle.auto_profile'
REQUIRED = {
    PROFILE: dict(auto_dub_p2=False, auto_publish=True, auto_publish_platforms=['bilibili'],
                  publish_typeid_mode='ai_summary', publish_translate_title=True,
                  publish_use_youtube_cover=True, asr_engine='auto', asr_language='auto',
                  translate_enabled=True, translate_model_id=MODEL, target_lang='zh',
                  bilingual=True, burn_in=True, video_codec='av1', use_intel_gpu=True,
                  ass_style='clean_white', primary_font_scale_percent=127,
                  secondary_font_scale_percent=90, youtube_subtitle_mode='off'),
    'subtitle.asr': dict(default_engine='openvino', default_model='whisper-large-v3-int8-ov',
                         openvino_device='GPU.0', openvino_vad_enabled=True),
    'subtitle.translate': dict(default_batch_size=50, default_parallelism=6, default_resume_checkpoints=True),
    'render.local_devices': dict(intel=dict(enabled=True, slots=2, codec='av1'),
                                 nvidia=dict(enabled=True, slots=3, codec='hevc', bit_depth=10),
                                 software_fallback=True),
}


def check(actual, expected):
    for key, value in expected.items():
        if isinstance(value, dict):
            check(actual[key], value)
        else:
            assert type(actual[key]) is type(value) and actual[key] == value, f'configuration drift: {key}'


def production_read(env, query):
    result = sp.run(['docker', '--host', 'unix:///var/run/docker.sock', 'exec', '-i',
                     '-e', 'PGOPTIONS=-c default_transaction_read_only=on -c statement_timeout=3000',
                     'postgres', 'psql', '-XAtq', '-U', 'videoroll', '-v', 'ON_ERROR_STOP=1', '-d', 'videoroll'],
                    input=query, capture_output=True, text=True, timeout=12, check=True, env=env)
    return result.stdout.strip()


def settings(env):
    # Project business settings only. Never export provider credentials or account rows.
    query = """BEGIN READ ONLY;
    SELECT jsonb_object_agg(key, CASE
      WHEN key='subtitle.asr' THEN value_json-array['model_download_proxy','groq_whisper','cloudflare_workers_ai','external_whisper']
      WHEN key='subtitle.translate' THEN (SELECT jsonb_object_agg(k,v) FROM jsonb_each(value_json) e(k,v)
        WHERE k LIKE 'default_%' OR k IN ('rag_enabled','rag_dictionary_enabled','rag_agent_skills_enabled',
        'rag_search_enabled','rag_embedding_provider','summary_model_id','summary_model_provider_id'))
      WHEN key='render.local_devices' THEN value_json-'nvidia_uuid'
      WHEN key='subtitle.auto_profile' THEN value_json-array['publish_title_prefix','auto_dub_p2_prefix']
      ELSE value_json END) FROM app_settings WHERE key IN ('subtitle.asr','subtitle.translate',
        'subtitle.auto_profile','render.local_devices','subtitle.task_queue','workflow.youtube_download_concurrency');
    COMMIT;"""
    cfg = json.loads(production_read(env, query))
    check(cfg, REQUIRED)
    return cfg


def log(*values):
    print(time.strftime('%H:%M:%S'), *values, flush=True)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


@contextmanager
def process(binary, role, env, user):
    with (Path(env['HOME']).parent / (role + '.log')).open('wb') as out:
        p = sp.Popen([binary, role], env=env, cwd=env['HOME'], user=user.pw_uid, group=user.pw_gid,
                     extra_groups=os.getgrouplist(user.pw_name, user.pw_gid), stdout=out, stderr=out,
                     start_new_session=True)
        try:
            yield p
        finally:
            if p.poll() is None:
                p.terminate()
            try:
                p.wait(12)
            except sp.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
                p.wait(5)


def create(f, env, args, user, vid):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        port = listener.getsockname()[1]
    env['VIDEOROLL_V2_BIND'] = f'127.0.0.1:{port}'

    def request(method, path, body=None):
        c = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
        try:
            c.request(method, path, body, {API_HEADER: f.token, 'Content-Type': 'application/json'})
            r = c.getresponse()
            return r.status, r.read()
        finally:
            c.close()

    with process(args.binary, 'api', env, user) as api:
        for _ in range(100):
            assert api.poll() is None
            try:
                if request('GET', '/ready')[0] == 200:
                    break
            except OSError:
                pass
            time.sleep(.1)
        else:
            raise RuntimeError('private API not ready')
        payload = {'url': 'https://www.youtube.com/watch?v=' + vid}
        status, data = request('POST', '/api/v1/auto/youtube', json.dumps(payload))
        assert status == 201, status
        body = json.loads(data)
        assert body['source_id'] == vid and not body['deduped']
        return str(uuid.UUID(body['task_id']))


def watch(f, args, env, user, stage):
    start = time.monotonic()
    last = None
    with process(args.binary, stage + '-worker', env, user) as p:
        while time.monotonic() - start < args.timeout:
            row = f.sql(f"SELECT state,attempts,available_at>now(),lease_until IS NOT NULL,last_error "
                        f"FROM vr2_jobs WHERE stage='{stage}'")
            if last != row:
                log(stage, row)
                last = row
            if stage == 'publish' and row.startswith('pending|') and row.endswith('|auto_publish_blocked:credential'):
                return
            if row.startswith('succeeded|'):
                return
            if (p.poll() is not None or row.startswith(('failed|', 'canceled|', 'unknown|'))
                    or (row.startswith('pending|') and row.split('|')[2] == 't')
                    or (row.startswith('pending|0|f|f|') and time.monotonic() - start > 15)):
                break
            time.sleep(1)
    raise RuntimeError(f'{stage} stopped: {last}')


class Gateway(BaseHTTPRequestHandler):
    """Optional host side. One provider, no redirects, no client-controlled upstream."""
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == CHAT
        n = int(self.headers['Content-Length'])
        assert 0 < n < 4 * 1024 * 1024
        raw = self.rfile.read(n)
        assert json.loads(raw)['model'] == MODEL
        c = http.client.HTTPSConnection(HOST, timeout=150)
        try:
            c.request('POST', CHAT, raw, {'Content-Type': 'application/json', 'Accept': self.headers.get('Accept','application/json'),
                                          'Authorization': self.headers['Authorization']})
            r = c.getresponse()
            data = r.read()
            log('HTTPS', HOST, MODEL, r.status)
            if r.status >= 400:
                try:
                    code = json.loads(data)['error']['code']
                    if isinstance(code, str) and re.fullmatch('[a-zA-Z0-9_-]{1,40}', code):
                        log('gateway error code', code)
                except (KeyError, TypeError, ValueError):
                    pass
            self.send_response(r.status)
            self.send_header('Content-Type', r.getheader('Content-Type', 'application/json'))
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        finally:
            c.close()


def live():
    # Only this listener has external networking. The child checks its namespace before reading settings.
    with tempfile.TemporaryDirectory() as td:
        path = str(Path(td) / 'model.sock')
        with socketserver.ThreadingUnixStreamServer(path, Gateway) as gateway:
            threading.Thread(target=gateway.serve_forever, daemon=True).start()
            try:
                sys.argv[1] = os.readlink('/proc/self/ns/net')
                os.unshare(os.CLONE_NEWNET)
                return main(path)
            finally:
                gateway.shutdown()


class Model(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == CHAT
        raw = self.rfile.read(int(self.headers['Content-Length']))
        body = json.loads(raw)
        model = body['model']
        assert model in self.server.models
        rows = json.loads(body['messages'][-1]['content'])
        kind = 'summary' if isinstance(rows, dict) and 'transcript' in rows else 'translate'
        log(self.server.mode, model, kind)
        self.server.calls.append((model, kind))
        if self.server.gateway:
            # Private host-side socket created by live(). Only the C backend opens its configured key.
            c = http.client.HTTPConnection('localhost', timeout=180)
            try:
                c.sock = socket.socket(socket.AF_UNIX)
                c.sock.settimeout(180)
                c.sock.connect(str(self.server.gateway))
                c.request('POST', self.path, raw, {'Content-Type': 'application/json', 'Accept': self.headers.get('Accept','application/json'),
                                                  'Authorization': self.headers['Authorization']})
                r = c.getresponse()
                status, response = r.status, r.read()
            finally:
                c.close()
        else:
            if kind == 'summary':
                output = {'summary': '离线测试：太阳与宇宙观测任务。'}
            else:
                if isinstance(rows, dict):
                    rows = rows['repair_rows']
                output = {'items': [{'i': row['i'], 'text': '离线翻译测试第%s句。' % row['i']} for row in rows]}
            response = json.dumps({'choices': [{'message': {'content': json.dumps(output, ensure_ascii=False)}}],
                                   'usage': {'prompt_tokens': 20, 'completion_tokens': 10, 'total_tokens': 30}}).encode()
            status = 200
        self.send_response(status)
        self.send_header('Content-Type', r.getheader('Content-Type','application/json') if self.server.gateway else 'application/json')
        self.send_header('Content-Length', str(len(response)))
        self.end_headers()
        self.wfile.write(response)


def caption_fixture(root, args, env):
    shutil.copyfile(args.captions, root / 'track.srt')
    wrapper = root / 'captions'
    wrapper.write_text('''#!/usr/bin/python3
import json, shutil, sys
from pathlib import Path
a = sys.argv[1:]
assert a[-1].endswith('watch?v=mrqXTHiphn0') and '--skip-download' in a
if '--dump-single-json' in a:
    print(json.dumps({'id':'mrqXTHiphn0','language':'en','subtitles':{'en':[{'ext':'srt'}]},'automatic_captions':{}}))
else:
    assert '--write-subs' in a and a[a.index('--sub-langs')+1]=='^en$'
    shutil.copyfile(Path(__file__).with_name('track.srt'), Path(a[a.index('--output')+1]).with_name('track.en.srt'))
''')
    wrapper.chmod(0o755)
    (root / 'track.srt').chmod(0o644)
    env.update(VIDEOROLL_V2_YT_DLP=str(wrapper), VIDEOROLL_C_INFERENCE='/bin/false')


def run(f, cfg, args, server):
    user = pwd.getpwnam('videoroll')
    root = f.root / 'media'
    root.mkdir()
    os.chown(root, user.pw_uid, user.pw_gid)
    (root / 'empty').mkdir()
    os.chown(root / 'empty', user.pw_uid, user.pw_gid)
    env = dict(f.env, HOME=str(root), DATABASE_URL=f.db, VIDEOROLL_V2_STORAGE_ROOT=str(root),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_STANDALONE='true',
               VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true', VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI='false',
               VIDEOROLL_V2_ENABLE_SAU_PUBLISH='false', VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH='false',
               VIDEOROLL_V2_REMOTE_RENDER='false', VIDEOROLL_V2_DUBBING_BACKEND='youdub',
               VIDEOROLL_V2_YOUDUB_RUNTIME=str(root / 'empty'), VIDEOROLL_V2_YOUDUB_PYTHON='/bin/false',
               VIDEOROLL_V2_YOUDUB_BRIDGE='/bin/false', VIDEOROLL_V2_WORKERS='9', VIDEOROLL_V2_SUBTITLE_SLOTS='3',
               SUBTITLE_WHISPER_MODEL_DIR='/DATA/videoroll/data/models/whisper', SUBTITLE_WHISPER_CPU_THREADS='0',
               SUBTITLE_WHISPER_NUM_WORKERS='1', SUBTITLE_OPENVINO_MODEL='whisper-large-v3-int8-ov',
               VIDEOROLL_V2_SILERO_RUNTIME='/opt/videoroll/runtime/silero-v6-ort-1.30.0',
               VIDEOROLL_V2_OPENVINO_RUNTIME='/opt/videoroll/runtime/openvino-2026.4.1',
               INTEL_GPU_RENDER_DEVICE='/dev/dri/renderD128', VIDEOROLL_V2_FFMPEG='/usr/bin/ffmpeg',
               VIDEOROLL_V2_FFPROBE='/usr/bin/ffprobe', VIDEOROLL_V2_YT_DLP='/bin/false')
    if args.captions:
        cfg[PROFILE].update(youtube_subtitle_mode='target', target_lang='en', prefer_youtube_subtitles=True)
        caption_fixture(root, args, env)
    cfg['workflow.global_pause'] = {'paused': True}
    cfg['subtitle.model_providers'] = {'providers': [{
        'id': cfg[PROFILE]['translate_model_provider_id'], 'name': 'isolated', 'api_type': 'openai',
        'base_url': f'http://127.0.0.1:{server.server_port}/v1', 'api_key_enc': 'dbplain:v1:fixture',
        'models': [{'id': m, 'enable_thinking': bool(server.gateway)} for m in server.models], 'max_retries': 1}]}
    if server.gateway:
        assert cfg[PROFILE]['translate_model_provider_id'] == PROVIDER
        assert server.models == {MODEL}
        encrypted = production_read(f.env, f"""SELECT p->>'api_key_enc' FROM app_settings,
            LATERAL jsonb_array_elements(value_json->'providers') p WHERE key='subtitle.model_providers'
            AND p->>'id'='{PROVIDER}' AND p->>'base_url'='https://{HOST}/v1' AND p->>'api_type'='openai';""")
        if not encrypted or '\n' in encrypted or encrypted.startswith('dbplain:'):
            raise RuntimeError('expected exactly one encrypted provider binding')
        cfg['subtitle.model_providers']['providers'][0]['api_key_enc'] = encrypted
    for key, value in cfg.items():
        encoded = json.dumps(value, ensure_ascii=False).replace("'", "''")
        statement = (f"INSERT INTO app_settings(key,value_json) VALUES('{key}','{encoded}') "
                     'ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;')
        assert f.inspect() == f.container
        sp.run(f.docker('exec', '-i', f.container, 'psql', '-Xq', '-U', 'postgres', '-v', 'ON_ERROR_STOP=1'),
               input=statement, env=f.env, capture_output=True, text=True, timeout=10, check=True)
    vid = SILENT if args.silent else VOICE
    task = create(f, env, args, user, vid)
    key = f'v2/raw/{task}/source.mp4'
    dest = root / key
    dest.parent.mkdir(parents=True)
    for d in (dest.parent, dest.parent.parent, dest.parent.parent.parent):
        os.chown(d, user.pw_uid, user.pw_gid)
    shutil.copyfile(args.source, dest)
    os.chown(dest, user.pw_uid, user.pw_gid)
    digest = sha(dest)
    log(vid, task, 'cached original', digest)
    if args.silent:
        assert digest == 'ed6dfd3b5bdd90385a7896a8fd20d2ade2c7a80137e99bc4eef76f18202a017d'
    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
          f"VALUES(gen_random_uuid(),'{task}','video_raw','{key}','{digest}',{dest.stat().st_size})")
    title = f'NASA {vid}'
    if not args.silent:
        metadata = json.loads(args.source.with_suffix('.info.json').read_bytes())
        assert metadata['id'] == vid and metadata['duration'] == 87
        title = metadata['title'].replace("'", "''")
        cover = dest.with_name('cover.jpg')
        sp.run(['/usr/bin/ffmpeg', '-v', 'error', '-i', args.source.with_suffix('.webp'), '-frames:v', '1', cover],
               check=True, timeout=10, env=f.env)
        os.chown(cover, user.pw_uid, user.pw_gid)
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
              f"VALUES(gen_random_uuid(),'{task}','cover_image','{cover.relative_to(root)}','{sha(cover)}',{cover.stat().st_size})")
    f.sql(f"INSERT INTO youtube_video_meta(task_id,source_id,title,description,webpage_url) VALUES "
          f"('{task}','{vid}','{title}','','https://www.youtube.com/watch?v={vid}') ON CONFLICT DO NOTHING")
    f.sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
    try:
        for stage in ('download', 'subtitle', 'render', 'dubbing'):
            stage_env = env.copy()
            if stage == 'subtitle' and server.gateway:
                stage_env['VIDEOROLL_FERNET_KEY_PATH'] = '/DATA/videoroll/data/secrets/fernet.key'
            watch(f, args, stage_env, user, stage)
            if stage == 'subtitle':
                verify_sub(f, root, server, args)
            if stage == 'render':
                verify_render(f, root, args, digest)
        assert f.sql("SELECT state FROM vr2_jobs WHERE stage='publish'") == 'pending'
        watch(f, args, dict(env, VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI='true',
                            VIDEOROLL_V2_C_BILIBILI_WORKER='true'), user, 'publish')
        assert f.sql("SELECT last_error FROM vr2_jobs WHERE stage='publish'") == 'auto_publish_blocked:credential'
        log('PASS P1 credential gate; no publication', server.mode)
    finally:
        log(f.sql('SELECT stage,state,attempts,result->\'no_speech\',result->\'render_metrics\' FROM vr2_jobs ORDER BY created_at'))
        log('files', [p.name for p in (root / 'v2/sub').rglob('*') if p.is_file()])
        log('usage', f.sql('SELECT operation,success,count(*) FROM ai_usage_events GROUP BY 1,2'))
        assert f.sql('SELECT count(*) FROM publish_jobs') == '0'


def verify_sub(f, root, server, args):
    result = json.loads(f.sql("SELECT result FROM vr2_jobs WHERE stage='subtitle'"))
    if args.silent:
        sub = (root / f.sql("SELECT storage_key FROM assets WHERE kind='segments_json'")).resolve()
        assert sub.is_relative_to(root) and json.loads(sub.read_bytes()) == []
        assert result['no_speech'] is True and not server.calls
        assert f.sql("SELECT count(*) FROM assets WHERE kind IN ('subtitle_ass','subtitle_srt')") == '0'
        assert f.sql('SELECT count(*) FROM ai_usage_events') == '0'
        log('PASS no_speech')
        return
    sub, = (root / 'v2/sub').glob('*/*/segments.json')
    data = json.loads(sub.read_bytes())
    assert data['source'] and not result.get('no_speech')
    work = sub.parent / 'work'
    assert (work / 'youtube-captions.json').exists() == bool(args.captions)
    assert bool(list(work.glob('asr-*.json'))) != bool(args.captions)
    if args.captions:
        assert not data['translation'] and not server.calls and data['source_language'] == 'en'
        assert data['source'][0]['text'] in args.captions.read_text()
        log('PASS official caption reuse, no ASR', len(data['source']))
        return
    assert data['translation']
    assert (MODEL, 'translate') in server.calls
    assert int(f.sql("SELECT count(*) FROM ai_usage_events WHERE success AND operation LIKE 'subtitle_translate%'"))
    checkpoints = list(work.glob('translation-*.json'))
    assert checkpoints and all(json.loads(p.read_bytes()) for p in checkpoints)
    ass = sub.with_name('subtitle.ass').read_text()
    sizes = dict(re.findall(r'^Style: (Default|Secondary),Noto Sans CJK SC,(\d+),', ass, re.M))
    assert int(sizes['Default']) > int(sizes['Secondary'])
    assert re.search(r'Dialogue: .*?\{\\rDefault\}.*?[\u4e00-\u9fff].*?\\N\{\\rSecondary\}.*?[a-zA-Z]', ass)
    log('PASS', 'caption reuse' if args.captions else 'ASR', len(data['source']), 'checkpoints', len(checkpoints), 'ASS', sizes)


def verify_render(f, root, args, digest):
    key, recorded = f.sql("SELECT storage_key,sha256 FROM assets WHERE kind='video_final'").split('|')
    final = (root / key).resolve()
    assert final.is_relative_to(root) and sha(final) == recorded
    assert (digest == recorded) == args.silent
    if not args.silent:
        codec = sp.check_output(['/usr/bin/ffprobe', '-v', 'error', '-select_streams', 'v:0',
                                 '-show_entries', 'stream=codec_name', '-of', 'csv=p=0', final], text=True)
        assert codec.strip() == 'av1'
        assert f.sql("SELECT result#>>'{render_metrics,encoder}' FROM vr2_jobs WHERE stage='render'") == 'av1_vaapi'
    log('PASS final', recorded)


def main(gateway_path=None):
    if not __debug__:
        raise RuntimeError('assertions required')
    if sys.argv[1:2] == ['--live']:
        raise SystemExit(live())
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_netns')
    parser.add_argument('binary', type=Path)
    parser.add_argument('source', type=Path)
    cases = parser.add_mutually_exclusive_group()
    cases.add_argument('--silent', action='store_true')
    cases.add_argument('--captions', type=Path)
    parser.add_argument('--timeout', type=int, default=600)
    args = parser.parse_args()
    args.binary = args.binary.resolve(strict=True)
    env = {'HOME': '/nonexistent', 'PATH': PATH, 'LC_ALL': 'C'}
    namespace_check(env, args.parent_netns)
    cfg = settings(env)
    with tempfile.TemporaryDirectory(dir='/4t') as td, ThreadingHTTPServer(('127.0.0.1', 0), Model) as server:
        root = Path(td)
        root.chmod(0o711)
        for binary in (args.binary, args.binary.with_name('videoroll-c-inference')):
            target = root / binary.name
            shutil.copyfile(binary, target)
            target.chmod(0o755)
        args.binary = root / args.binary.name
        server.models = {MODEL, cfg['subtitle.translate'].get('summary_model_id') or MODEL}
        server.calls = []
        server.gateway = gateway_path
        server.mode = 'model-gateway' if server.gateway else 'STUB (not live translation)'
        log('isolated PG18, loopback only', server.mode)
        f = Fixture(root, env)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            f.init()
            run(f, cfg, args, server)
        finally:
            server.shutdown()
            f.close()


if __name__ == '__main__':
    main()
