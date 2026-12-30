#!/usr/bin/env python3
"""Run with the path of a Debug backend build. Requires cached pgvector:pg18."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from threading import Thread
from urllib.parse import parse_qs, urlparse
from uuid import uuid4

os.environ['VIDEOROLL_RUST_TEST_BINARY'] = '/nonexistent/no-rust-worker'
import bilibili_historical_p2_admission_differential as historical
import bilibili_p2_admission_differential as admission
import source_recovery_differential as pg

MEDIA = b'fixture' * 6
FILENAME = 'mock_p2_file'
TITLE = '【中配】Mock P2'
EVIDENCE = 'fixture owner archive contains the exact recorded CID'


class Member(BaseHTTPRequestHandler):
    """Owner and edit shapes from rust/tests/historical_p2_append_isolated.py."""
    def log_message(self, *args):
        pass

    def reply(self, value):
        body = json.dumps(value).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        assert url.path == '/x/vupre/web/archive/view'
        aid = int(parse_qs(url.query)['aid'][0])
        self.server.counts['view'] += 1
        self.reply({'code': 0, 'data': self.server.archives[aid]})

    def do_POST(self):
        url = urlparse(self.path)
        aid = int(parse_qs(url.query)['aid'][0])
        body = self.rfile.read(int(self.headers['Content-Length']))
        record = self.server.archives[aid]
        if url.path == '/bucket/dub.mp4':
            self.server.counts['upload'] += 1
            assert body == self.server.media.get(aid, MEDIA)
            if self.server.mode == 'drop-upload':
                self.close_connection = True
                return
            return self.reply({'OK': 1, 'filename': FILENAME, 'biz_id': 41002})
        assert url.path == '/x/vu/web/edit'
        self.server.counts['edit'] += 1
        data = json.loads(body)
        assert data['aid'] == aid and data['topic_id'] == 121 and data['mission_id'] == 987
        assert data['videos'] == [record['videos'][0], self.server.p2]
        assert len(record['videos']) == 1
        if self.server.mode != 'delayed':
            record['videos'] = data['videos']
        if self.server.mode == 'drop-edit':
            self.close_connection = True
            return
        self.reply({'code': 0, 'data': {'accepted': True}})


def compile_driver(build, exe):
    subprocess.run(['cc', '-std=c17', '-g', '-Wall', '-Wextra', '-Werror', '-DVR_TEST_ONLY_P2_FIXTURE',
        '-Iinclude', '-Ithird_party/yyjson/src', 'tests/bili_p2_recovery_fixture.c',
        'src/services/bili_p2_worker_draft.c', 'src/services/bili_p2_edit_core.c',
        '-Wl,--wrap=curl_easy_perform', '-L'+str(build), '-lvr_services', '-lvr_json', '-lvr_yyjson',
        '-lvr_auth', '-lvr_db', '-lvr_crypto', '-lvr_storage', '-lvr_app', '-lpq', '-lcurl', '-lcrypto',
        '-licuuc', '-lm', '-o', exe], cwd=Path(__file__).resolve().parents[1], check=True, timeout=60)


def local_media(root):
    p1, p2 = root / "fixture-p1.mp4", root / "fixture-p2.mp4"
    args = ["ffmpeg", "-nostdin", "-v", "error", "-threads", "1", "-filter_threads", "1"]
    tone = lambda hz: ["-f", "lavfi", "-i", f"sine=frequency={hz}:sample_rate=44100"]
    subprocess.run(args + ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=8", *tone(400),
                           "-t", "1", "-c:v", "mpeg4", "-c:a", "aac", str(p1)], check=True, timeout=10)
    subprocess.run(args + ["-i", str(p1), *tone(800), "-map", "0:v:0", "-map", "1:a:0",
                           "-t", "1", "-c:v", "copy", "-c:a", "aac", str(p2)], check=True, timeout=10)
    return p1.read_bytes(), p2.read_bytes()


def local_seed(aid, original, media, *, mode):
    case = {field: str(uuid4()) for field in ("task", "pub", "dub", "workflow", "asset", "native")}
    t, p, d, w, a, n = (case[field] for field in ("task", "pub", "dub", "workflow", "asset", "native"))
    key = case["key"] = f"v2/dubbing/{t}/{d}.mp4"
    cid = case["cid"] = aid + 10
    sha = hashlib.sha256(media).hexdigest()
    size = len(media)
    p1_sha = hashlib.sha256(original).hexdigest()
    source_sha = "0" * 64 if mode == "wrong-source-sha" else p1_sha
    js = admission.js
    p1 = {"mode": "web", "result": {"aid": aid, "bvid": "BVfixture"},
          "video_parts": [{"upload": {"biz_id": cid}}]}
    receipt = {"native_id": n, "engine": "youdub", "video_key": key,
               "result": {"storage_key": key, "sha256": sha, "size_bytes": size},
               "render_metrics": {"render_location": "local"},
               "local_render_identity": {"schema": 2, "p1_video": source_sha}}
    proof = dict(source="local_dubbing", publish_job_id=p, dubbing_job_id=d, workflow_id=w, generation=1,
                 aid=aid, p1_cid=cid, bvid="BVfixture", video_key=key, sha256=sha, size_bytes=size)
    if mode == "mixed-proof":
        proof["recovery_id"] = d
    pg.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES
        ('{t}','local','authorized','published','rust');
        INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid,response_json,meta_json) VALUES
        ('{p}','{t}','bilibili','published','{aid}','BVfixture',{js(p1)},'{{}}');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES
        ('{w}','{t}',1,'succeeded','dubbing',{js({"post_publish_p2": p})});
        INSERT INTO operation_inbox(id,task_id,workflow_id,generation,stage,operation_key,runtime_engine,
            status,max_attempts,result_json,dubbing_model_job_id,dubbing_model_status,dubbing_output_video_key,
            dubbing_source_video_key,dubbing_source_srt_key,dubbing_run_created_at) VALUES
        ('{d}','{t}','{w}',1,'dubbing','fixture:{d}','rust-v2','succeeded',1,{js(receipt)},'{n}','succeeded','{key}',
            'v2/raw/{t}/p1.mp4','v2/sub/{t}/subtitle.srt',now());
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES
        ('{a}','{t}','video_dubbed','{key}','{sha}',{size}),
        ('{uuid4()}','{t}','video_final','v2/render/{t}/p1.mp4','{p1_sha}',{len(original)});
        INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES
        ('{key}','{sha}',{size},'live',now()+interval '2 days');
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES
        ('{key}','workflow','{w}','video_dubbed'),('{key}','native_bilibili_p2','{p}','p2_video');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,completed_at,
            p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at) VALUES
        ('{p}','rust-historical-p2-append:{p}','rust-historical-p2-append','{t}','completed',{js(proof)},
            now(),'{d}',{aid},'{key}','{TITLE}','queued',1,now());
        DELETE FROM app_settings WHERE key IN ('runtime.bilibili.throttle.upload','runtime.bilibili.throttle.submit')""")
    if mode == "stale-generation":
        pg.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES "
               f"('{uuid4()}','{t}',2,'succeeded','dubbing','{{}}')")
    if mode == "missing-workflow-ref":
        pg.sql(f"DELETE FROM storage_object_refs WHERE owner_type='workflow' AND owner_id='{w}'")
    return case


def run(build, root, server):
    exe = root / 'p2-fixture'
    compile_driver(build, exe)
    env = dict(pg.env_for(root, admission.init(root)), VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true',
               VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE='true', VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL='false',
               VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI='true', VIDEOROLL_V2_BILIBILI_COOKIE='SESSDATA=video-roll-test',
               VIDEOROLL_V2_BILIBILI_CSRF='1234567890123456')
    marker = str(uuid4())
    pg.sql(f"CREATE TABLE p2_fixture(marker uuid); INSERT INTO p2_fixture VALUES ('{marker}')")
    server.archives = {}
    server.media = {}
    server.p2 = {'cid': 41002, 'filename': FILENAME, 'title': TITLE, 'desc': ''}

    def invoke(op, payload='', code=0):
        cmd = [exe, marker, str(server.server_port), op, case['task'], case['pub'], payload]
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=15)
        assert proc.returncode == code, (mode, op, proc.returncode, proc.stdout, proc.stderr)
        return proc.stdout.strip()

    def call(op, body=None, expected=200):
        status, answer = invoke(op, json.dumps(body)).split(' ', 1)
        assert int(status) == expected, (mode, op, status, answer)
        if expected == 200:
            return json.loads(answer)

    def expire():
        out = subprocess.check_output([build/'videoroll-c', 'historical-p2-reconcile-tick'],
                                      env=env, text=True, timeout=15)
        return int(out.split(':')[-1])

    def check(state, receipt):
        snap = historical.snapshot(pg, case)
        row = call('read')
        assert snap['pubs'] == original and not snap['flows']
        assert row['state'] == snap['append']['state'] == state, (mode, row)
        assert row['dubbing_job_id'] == case['dub'] and snap['append']['dubbing_job_id'] == case['recovery']
        assert row['attempt'] == 1 and row['uploaded_cid'] == snap['append']['uploaded_cid'] == receipt
        assert row['uploaded_filename'] == (FILENAME if receipt else None)
        assert sum(r['owner_type']=='native_bilibili_p2' for r in snap['refs']) == (state not in ('published','failed'))
        assert any(r['owner_type']=='task' for r in snap['refs'])
        if state == 'published':
            assert row['finished_at'] and row['last_error'] is None
        return snap

    # A native intent with an equally old lease belongs to a separate worker.
    mode = 'native'
    native = admission.seed(900001)
    case = dict(zip(('task','pub','dub','key'),native))
    assert call('admit', {'dubbing_job_id':case['dub'],'title':TITLE})['state']=='queued'
    pg.sql(f"UPDATE operation_inbox SET p2_state='uploading',p2_claimed_at=now()-interval '1 hour' "
           f"WHERE id='{case['pub']}'")
    untouched = admission.snapshot(native)
    assert expire()==0

    # Older native work must not be claimed or block a historical append.
    queued = admission.seed(900002)
    case = dict(zip(('task','pub','dub','key'),queued))
    assert call('admit', {'dubbing_job_id':case['dub'],'title':TITLE})['state']=='queued'
    queued_before = admission.snapshot(queued)
    assert invoke('tick')=='idle'

    for aid, mode in enumerate(('normal','wait-upload','wait-submit','empty-upload','cancel-submit','lost-upload','saved-upload','lost-edit','wrong-p1',
                                'delayed','uploaded','present','wrong-resumed-p1','duplicate-cid','drop-upload','drop-edit'), 34001):
        server.counts = counts = Counter()
        server.mode = mode
        case = historical.seed(pg, aid)
        pub = case['pub']
        path = root / case['key']
        path.parent.mkdir(parents=True)
        path.write_bytes(MEDIA)
        sha = hashlib.sha256(MEDIA).hexdigest()
        pg.sql(f"""UPDATE assets SET sha256='{sha}' WHERE id='{case['asset']}';
            UPDATE storage_objects SET checksum_sha256='{sha}' WHERE storage_key='{case['key']}';
            UPDATE operation_inbox SET result_json=result_json||jsonb_build_object('sha256','{sha}')
              WHERE id='{case['recovery']}';
            DELETE FROM app_settings WHERE key IN ('runtime.bilibili.throttle.upload','runtime.bilibili.throttle.submit')""")
        original = historical.snapshot(pg, case)['pubs']
        p1 = {'cid': case['cid'], 'filename': 'p1_video', 'title': 'P1 original', 'desc': 'P1'}
        if mode in ('wrong-p1','wrong-resumed-p1'):
            p1['cid'] += 1
        archive = {'aid': aid, 'bvid': 'BVfixture', 'title': 'original title', 'copyright': 2,
                   'tid': 171, 'tag': 'electronics', 'desc': 'original source', 'topic_id': 121, 'mission_id': 987}
        server.archives[aid] = record = {'archive': archive, 'videos': [p1]}
        body = {'dubbing_job_id': case['dub'], 'title': TITLE}
        assert call('admit',body)['state'] == 'queued'
        check('queued',None)
        resumed = mode in ('uploaded','present','wrong-resumed-p1','duplicate-cid')
        receipt = None if mode in ('wrong-p1','lost-upload','empty-upload','drop-upload') else 41002
        if mode in ('saved-upload','wait-submit','wait-upload','cancel-submit'):
            stage = 'upload' if mode=='wait-upload' else 'submit'
            pg.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES ('runtime.bilibili.throttle.{stage}',"
                   "jsonb_build_object('not_before',extract(epoch FROM now())+3600),1)")
        if mode == 'duplicate-cid':
            receipt = p1['cid']
        if resumed:
            pg.sql(f"UPDATE vr2_bilibili_p2_appends SET state='uploaded',uploaded_filename='{FILENAME}',"
                   f"uploaded_cid={receipt} WHERE publish_job_id='{pub}'")
            if mode == 'present':
                record['videos'].append(server.p2)
            assert expire() == 0
        crash = {'lost-upload':71,'lost-edit':72,'saved-upload':73}.get(mode)
        if crash or mode=='cancel-submit':
            if crash:
                invoke('tick',mode,crash)
            else:
                assert invoke('tick',mode)=='retained'
            state = 'submitting' if receipt else 'uploading'
            fresh = check(state,receipt)
            assert expire()==0 and invoke('tick')=='idle' and check(state,receipt)==fresh
            pg.sql(f"UPDATE operation_inbox SET p2_claimed_at=now()-interval '31 minutes' WHERE id='{pub}'")
            stale = check(state,receipt)['append']
            if mode=='lost-upload':
                disabled = subprocess.run([build/'videoroll-c','historical-p2-reconcile-tick'],
                    env=dict(env,VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='false'),capture_output=True,timeout=15)
                assert disabled.returncode==1 and check(state,receipt)['append']==stale
            with ThreadPoolExecutor(max_workers=2) as pool:
                assert sorted(pool.map(lambda _:expire(), range(2))) == [0,1]
            pending = check('unknown',receipt)
            assert {k for k,v in stale.items() if pending['append'][k]!=v} == {'state','last_error','updated_at'}
            assert 'manual verification' in pending['append']['last_error']
            assert not pending['append']['finished_at']
            assert invoke('tick')=='idle' and expire()==0
            call('admit',body,409)
            call('resolve',{'published':False,'evidence':EVIDENCE},409)
            proof = {'published':True,'evidence':EVIDENCE}
            if mode=='lost-edit':
                for videos in ([p1], [dict(p1,cid=999),server.p2], [p1,dict(server.p2,cid=999)],
                               [p1,server.p2,dict(server.p2,cid=999)]):
                    record['videos']=videos
                    call('resolve',proof,409)
                    assert check('unknown',receipt)==pending
                record['videos']=[p1,server.p2]
                archive['bvid']='BVwrong'
                call('resolve',proof,409)
                assert check('unknown',receipt)==pending
                archive['bvid']='BVfixture'
                path.write_bytes(b'X'*len(MEDIA))
                call('resolve',proof,409)
                assert check('unknown',receipt)==pending
                path.write_bytes(MEDIA)
                result=call('resolve',proof)
                assert result['operator_evidence']==EVIDENCE and result['state']=='published'
                call('resolve',proof,409)
            else:
                if mode=='lost-upload':
                    # Even a plausible second part cannot replace a lost CID.
                    record['videos'].append(server.p2)
                call('resolve',proof,409)
                assert check('unknown',receipt)==pending
        else:
            assert invoke('tick',mode)=='settled'
        if mode in ('drop-upload','drop-edit'):
            # The observer survived: no lease ageing or stale tick needed.
            pending = check('unknown',receipt)
            assert pending['append']['finished_at']
            expected = ('P2 upload outcome unknown; manual verification required' if not receipt else
                        'P2 edit may have succeeded; verify author-side CID before resolving')
            assert pending['append']['last_error']==expected
            before = counts.copy()
            assert invoke('tick')=='idle' and counts==before
            call('admit',body,409)
            call('resolve',{'published':False,'evidence':EVIDENCE},409)
            assert check('unknown',receipt)==pending
            proof = {'published':True,'evidence':EVIDENCE}
            if mode=='drop-edit':
                assert call('resolve',proof)['state']=='published'
            else:
                call('resolve',proof,409)
                assert check('unknown',receipt)==pending
        state = {'drop-upload':'unknown','empty-upload':'unknown','cancel-submit':'unknown','lost-upload':'unknown','saved-upload':'unknown','wrong-p1':'failed',
                 'wrong-resumed-p1':'unknown','delayed':'unknown','duplicate-cid':'unknown'}.get(mode,'published')
        final = check(state,receipt)
        before = counts.copy()
        if mode == 'duplicate-cid':
            # The ledger and owner both repeat P1. Never certify the bogus P2.
            record['videos']=[p1,dict(server.p2,cid=p1['cid'])]
            call('resolve',{'published':True,'evidence':EVIDENCE},409)
        assert invoke('tick')=='idle' and expire()==0
        call('admit',body,409)
        assert check(state,receipt)==final and counts==before
        assert counts['upload']==int(not resumed and mode!='wrong-p1')
        assert counts['edit']==int(mode in ('normal','wait-upload','wait-submit','lost-edit','delayed','uploaded','drop-edit'))
        print('PASS',mode,state,'cid',receipt,dict(counts),flush=True)
    assert admission.snapshot(native)==untouched
    assert admission.snapshot(queued)==queued_before
    print('PASS stale and queued native claims untouched')

    original, media = local_media(root)
    local_modes = ("normal", "drop-upload", "drop-edit", "stale-generation", "missing-workflow-ref",
                   "changed-file", "wrong-owner-cid", "wrong-source-sha", "uploaded", "mixed-proof")
    for aid, mode in enumerate(local_modes, 35001):
        case = local_seed(aid, original, media, mode=mode)
        t, pub, dub = (case[k] for k in ("task", "pub", "dub"))
        server.mode, server.counts = mode, Counter()
        server.media[aid] = media
        path = root / case["key"]
        path.parent.mkdir(parents=True)
        path.write_bytes(media if mode != "changed-file" else media[:-1] + bytes([media[-1] ^ 1]))
        p1 = {"cid": case["cid"] + (mode == "wrong-owner-cid"), "filename": "p1_video",
              "title": "P1 original", "desc": "P1"}
        record = server.archives[aid] = {"archive": {"aid": aid, "bvid": "BVfixture", "title": "original title",
            "copyright": 2, "tid": 171, "tag": "electronics", "desc": "original source",
            "topic_id": 121, "mission_id": 987}, "videos": [p1]}
        def original_rows():
            return pg.sql(f"SELECT jsonb_build_array((SELECT to_jsonb(p) FROM publish_jobs p WHERE id='{pub}'),"
                          f"(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),"
                          f"(SELECT to_jsonb(d) FROM operation_inbox d WHERE id='{dub}'))")
        before = original_rows()
        if mode == "uploaded":
            pg.sql(f"UPDATE operation_inbox SET p2_state='uploaded',p2_uploaded_cid=41002,"
                   f"p2_uploaded_filename='{FILENAME}' WHERE id='{pub}'")
        out = invoke("tick", mode)
        assert out == ("held" if mode == "mixed-proof" else "settled"), (mode, out)
        state = {"normal": "published", "uploaded": "published", "mixed-proof": "queued", "drop-upload": "unknown",
                 "drop-edit": "unknown"}.get(mode, "failed")
        cid = 41002 if mode in ("normal", "drop-edit", "uploaded") else ""
        row = pg.sql(f"SELECT p2_state,p2_attempt,p2_uploaded_cid FROM operation_inbox WHERE id='{pub}'")
        assert row == f"{state}|1|{cid}", (mode, row)
        pins = pg.sql(f"SELECT count(*) FROM storage_object_refs WHERE owner_type='native_bilibili_p2' AND owner_id='{pub}'")
        assert pins == ("1" if state in ("unknown", "queued") else "0"), (mode, pins)
        counts = server.counts.copy()
        assert invoke("tick", mode) == ("held" if state == "queued" else "idle")
        assert original_rows() == before and server.counts == counts and record["videos"][0] == p1
        assert counts["upload"] == (mode in ("normal", "drop-upload", "drop-edit"))
        assert counts["edit"] == (mode in ("normal", "drop-edit", "uploaded"))
        print("PASS local", mode, state, dict(counts), flush=True)
    assert admission.snapshot(native)==untouched and admission.snapshot(queued)==queued_before


if __name__=='__main__':
    if not __debug__:
        raise RuntimeError('assertions required')
    with tempfile.TemporaryDirectory(prefix='vr-p2-recovery-',dir='/tmp') as tmp, HTTPServer(('127.0.0.1',0),Member) as server:
        thread=Thread(target=server.serve_forever,daemon=True)
        thread.start()
        try:
            run(Path(sys.argv[1]).resolve(),Path(tmp),server)
        finally:
            server.shutdown()
            thread.join()
            if pg.created:
                subprocess.run(['docker','rm','-f','-v',pg.CONTAINER],check=True,stdout=subprocess.DEVNULL)
