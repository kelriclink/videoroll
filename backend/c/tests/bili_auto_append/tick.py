#!/usr/bin/env python3
"""Exercise admission on synthetic files + migrated private PostgreSQL only."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
from uuid import NAMESPACE_OID, uuid4, uuid5

TESTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TESTS))
from bili_p2_reconcile_tick import race
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

COMMAND = 'bili-auto-append-tick'
AUTO = 'VIDEOROLL_C_ENABLE_BILI_AUTO_APPEND'
NATIVE = 'VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI'


def standalone(root, env):
    """Also usable without changing the shared build or command dispatcher."""
    binary = root / 'driver'
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpq', 'libcrypto', 'icu-uc'],
                                    env=env, text=True, timeout=5).split()
    cmd = ['cc', '-std=c11', '-O1', '-Iinclude', '-Isrc/app', '-Ithird_party/yyjson/src',
           '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', 'src/app/bili_auto_append.c',
           'src/app/config.c', 'src/app/error.c', 'src/infra/db/postgres.c', 'src/infra/storage/safe_read.c',
           'src/services/terminal_youdub.c', 'src/services/subtitle_request.c', 'src/services/management.c',
           '-x', 'c', '-', '-o', str(binary), *flags, '-pthread']
    subprocess.run(cmd, input='#include "bili_auto_append.h"\nint main(void){return vr_bili_auto_append_main();}\n',
                   cwd=TESTS.parent, env=env, text=True, check=True, timeout=45)
    return binary


def exercise(db, binary):
    sql = db.sql
    root = db.root / 'media'
    environment = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
                       VIDEOROLL_V2_STORAGE_ROOT=str(root), **{NATIVE: 'true', AUTO: 'true'})

    def tick(rc=0, **extra):
        env = {k: v for k, v in {**environment, **extra}.items() if v is not None}
        run = subprocess.run([binary, COMMAND], env=env, capture_output=True, text=True, timeout=24)
        assert run.returncode == rc, (run.stdout, run.stderr)
        assert all(x not in run.stdout + run.stderr for x in (db.password, db.token, 'private-error', 'private-bvid'))
        return run

    def seed(label, aid, *, other_flow=False):
        task, flow, pub, dub = [uuid4() for _ in range(4)]
        pflow = uuid4() if other_flow else flow
        model = uuid5(NAMESPACE_OID, 'VideoRoll-v2-YouDub:' + str(flow))
        raw, srt = f'v2/raw/{task}/source.mp4', f'v2/sub/{task}/{flow}/subtitle.srt'
        key = f'v2/dubbing/{task}/{dub}.mp4'
        file = root / key
        file.parent.mkdir(parents=True)
        data = b'private synthetic media ' + label.encode()
        file.write_bytes(data)
        sha, size = hashlib.sha256(data).hexdigest(), len(data)
        prior = f",('{pflow}','{task}',1,'succeeded','publish','{{}}')" if other_flow else ''
        sql(f"""
            INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
                VALUES('{task}','local','own','published','rust');
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                VALUES('{flow}','{task}',2,'succeeded','dubbing',
                  '{{"post_publish_auto_append":true,"post_publish_p2":"{pub}"}}'){prior};
            INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,operation_key,state,stage,result) VALUES
              ('{pub}','{task}','{pflow}',{1 if other_flow else 2},'{label}','succeeded','publish',
              '{{"native_bilibili":true,"confirmed":true,"parts":1,"aid":{aid},"bvid":"BVprivate-bvid",
                 "submitted_meta":{{"title":"　【熟肉】测试🎥 "}}}}'),
              ('{dub}','{task}','{flow}',2,'{label}:dub','succeeded','dubbing',
              '{{"engine":"youdub","native_id":"{model}","video_key":"{key}","quality_segments":null,
                 "result":{{"storage_key":"{key}","sha256":"{sha}","size_bytes":{size}}}}}');
            INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid,response_json)
                VALUES('{pub}','{task}','bilibili','published','{aid}','BVprivate-bvid','{{"parts":1}}');
            UPDATE operation_inbox SET dubbing_source_video_key='{raw}',dubbing_source_srt_key='{srt}',
                dubbing_output_video_key='{key}',dubbing_model_job_id='{model}',dubbing_model_status='succeeded',
                dubbing_run_created_at=now() WHERE id='{dub}';
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES
                (gen_random_uuid(),'{task}','video_raw','{raw}',NULL,NULL),
                (gen_random_uuid(),'{task}','subtitle_srt','{srt}',NULL,NULL),
                (gen_random_uuid(),'{task}','video_dubbed','{key}','{sha}',{size});
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
                VALUES('{key}','{sha}',{size},'live',now());
        """)
        return file

    sql("""
        CREATE FUNCTION snapshot() RETURNS text LANGUAGE sql AS $$
          SELECT md5(jsonb_build_array((SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM operation_inbox i),
            (SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p),
            (SELECT jsonb_agg(to_jsonb(f) ORDER BY owner_id,storage_key) FROM storage_object_refs f))::text)
        $$;
        INSERT INTO app_settings(key,value_json) VALUES('publish.platforms','{"bilibili":false}');
    """)
    seed('legacy', 1)
    seed('shared', 2, other_flow=True)
    sql("""UPDATE vr2_jobs SET result=result||jsonb_build_object('shared_dub_title_prefix','【双语】',
               'original_title_prefix','【原版】','submitted_meta',jsonb_build_object('title',
               '【双语】 【原版】　【熟肉】'||repeat('字🎥',50))) WHERE operation_key='shared';
           CREATE TABLE prior AS TABLE operation_inbox; CREATE TABLE published AS TABLE publish_jobs;""")
    before = sql('SELECT snapshot()')
    for gate in (AUTO, NATIVE):
        for value in (None, 'false', '1', 'TRUE'):
            assert gate in tick(rc=2, DATABASE_URL='', **{gate: value}).stderr
    tick(rc=2, VIDEOROLL_V2_INTERNAL_TOKEN='short')
    assert 'queued=0' in tick().stdout and sql('SELECT snapshot()') == before
    sql("DELETE FROM app_settings WHERE key='publish.platforms'")
    assert 'queued=0' in tick().stdout and sql('SELECT snapshot()') == before
    sql("""INSERT INTO app_settings(key,value_json) VALUES('publish.platforms','{"bilibili":true}')""")
    assert 'queued=2 held=0 failed=0' in tick().stdout
    assert sql("""
        SELECT bool_and((to_jsonb(i)-cols)=(to_jsonb(b)-cols)) FROM operation_inbox i JOIN prior b USING(id),
          (SELECT ARRAY['p2_dubbing_job_id','p2_aid','p2_title','p2_state','p2_attempt','p2_created_at',
                   'p2_output_video_key','updated_at'] cols) x;
        SELECT NOT EXISTS(TABLE published EXCEPT TABLE publish_jobs) AND NOT EXISTS(TABLE publish_jobs EXCEPT TABLE published);
        SELECT count(*)=2 AND bool_and(p.p2_state='queued' AND p.p2_attempt=1 AND p.updated_at=p.p2_created_at
          AND p.p2_aid::text=p.result_json->>'aid' AND d.dubbing_output_video_key=p.p2_output_video_key
          AND f.storage_key=p.p2_output_video_key AND f.owner_type='native_bilibili_p2' AND f.role='p2_video'
          AND p.p2_title=CASE p.operation_key WHEN 'shared' THEN '【双语】'||repeat('字🎥',35)||'（中文配音）'
             ELSE '【中配】测试🎥' END)
         FROM operation_inbox p JOIN operation_inbox d ON p.p2_dubbing_job_id=d.id
         JOIN storage_object_refs f ON f.owner_id=p.id;
    """) == 't\nt\nt'
    before = sql('SELECT snapshot()')
    assert 'queued=0' in tick().stdout and sql('SELECT snapshot()') == before
    print('PASS strict switches, disabled platform, both title policies, immutable P1, exact pins, no replay', flush=True)

    for i, label in enumerate(('echo','missing','quality','skipped','foreign','stale','wrong','typed','multi',
                               'gc','fake','tamper','symlink','hash','partial','off','empty','model'), 10):
        path = seed(label, i)
        if label == 'tamper':
            path.write_bytes(b'X' * path.stat().st_size)
        if label == 'symlink':
            target = path.with_suffix('.real')
            # Both paths are freshly created and private to this fixture.
            assert path.resolve().is_relative_to(root.resolve()) and not target.exists()
            path.rename(target)
            path.symlink_to(target)
    seed('duplicate', 1)
    sql("""
        UPDATE vr2_jobs SET result=result||'{"engine":"index-echo","quality_review":{"status":"passed"}}' WHERE operation_key='echo:dub';
        UPDATE vr2_jobs SET result=result-'engine' WHERE operation_key='missing:dub';
        UPDATE vr2_jobs SET result=result||'{"quality_review":{"status":"needs_review"}}' WHERE operation_key='quality:dub';
        UPDATE vr2_jobs SET result=result||'{"skipped":false}' WHERE operation_key='skipped:dub';
        UPDATE vr2_jobs SET result=result-'result' WHERE operation_key='fake:dub';
        UPDATE vr2_jobs SET result=result||'{"aid":"17"}' WHERE operation_key='typed';
        UPDATE vr2_jobs SET result=result||'{"parts":2}' WHERE operation_key='multi';
        UPDATE operation_inbox SET p2_uploaded_cid=42 WHERE operation_key='partial';
        UPDATE operation_inbox SET dubbing_source_srt_key='' WHERE operation_key='empty:dub';
        UPDATE operation_inbox SET dubbing_model_job_id=gen_random_uuid() WHERE operation_key='model:dub';
        UPDATE operation_inbox SET result_json=result_json||jsonb_build_object('native_id',dubbing_model_job_id) WHERE operation_key='model:dub';
        UPDATE vr2_workflows SET configuration=configuration||'{"post_publish_auto_append":"true"}'
          WHERE id=(SELECT workflow_id FROM vr2_jobs WHERE operation_key='off:dub');
        UPDATE publish_jobs SET bvid='BVother' WHERE id=(SELECT id FROM vr2_jobs WHERE operation_key='wrong');
        UPDATE storage_objects SET state='deleting' WHERE storage_key=(SELECT dubbing_output_video_key FROM operation_inbox WHERE operation_key='gc:dub');
        UPDATE storage_objects SET checksum_sha256=repeat('0',64) WHERE storage_key=(SELECT dubbing_output_video_key FROM operation_inbox WHERE operation_key='hash:dub');
        INSERT INTO assets(id,task_id,kind,storage_key) SELECT gen_random_uuid(),task_id,'subtitle_srt','later.srt' FROM vr2_jobs WHERE operation_key='stale';
        UPDATE assets SET storage_key='v2/raw/'||gen_random_uuid()||'/raw.mp4' WHERE kind='video_raw'
          AND task_id=(SELECT task_id FROM vr2_jobs WHERE operation_key='foreign');
        UPDATE operation_inbox i SET dubbing_source_video_key=a.storage_key FROM assets a
          WHERE i.operation_key='foreign:dub' AND a.task_id=i.task_id AND a.kind='video_raw';
    """)
    before = sql('SELECT snapshot()')
    assert 'queued=0' in tick().stdout and sql('SELECT snapshot()') == before
    sql("UPDATE vr2_workflows SET configuration='{}'")
    print('PASS skipped, review, Echo, model UUID, source namespace/currentness, digest, symlink, GC, P1 and aid guards', flush=True)

    seed('race', 31)
    seed('moved', 32)
    seed('moved-quality', 33)
    lock = "SELECT 1 FROM tasks FOR UPDATE"
    changes = """UPDATE storage_objects SET state='deleting' WHERE storage_key=(SELECT dubbing_output_video_key
        FROM operation_inbox WHERE operation_key='moved:dub');
        UPDATE vr2_jobs SET result=result||'{"quality_review":{"status":"needs_review"}}' WHERE operation_key='moved-quality:dub'"""
    runs = race(db, tick, lock, changes, workers=2)
    assert runs == ['P2 auto append: queued=0 held=3 failed=0','P2 auto append: queued=1 held=2 failed=0'], runs
    assert sql("SELECT string_agg(operation_key,',') FROM operation_inbox WHERE p2_aid>=31") == 'race'
    seed('aid', 34)
    change = """INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,
             p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at)
        SELECT h,'hist','rust-historical-p2-append',task_id,'completed',jsonb_build_object('publish_job_id',h),
             id,34,'history','history','unknown',1,now() FROM operation_inbox,gen_random_uuid() h WHERE operation_key='moved:dub'"""
    assert race(db, tick, 'SELECT pg_advisory_xact_lock(34)', change) == ['P2 auto append: queued=0 held=1 failed=0']
    print('PASS competing ticks, in-flight GC/quality changes, historical aid collision after lock wait', flush=True)

    seed('fault', 40)
    seed('next', 41)
    sql("""CREATE FUNCTION fault() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
          RAISE EXCEPTION 'private-error'; END $$;
        CREATE TRIGGER pin_fault BEFORE INSERT ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION fault();""")
    before = sql('SELECT snapshot()')
    assert 'failed=2' in tick(rc=1).stdout and sql('SELECT snapshot()') == before
    sql("""DROP TRIGGER pin_fault ON storage_object_refs;
        CREATE FUNCTION disturb() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            UPDATE operation_inbox SET result_json='{}' WHERE id=NEW.owner_id;
            RETURN NEW; END $$;
        CREATE TRIGGER disturb AFTER INSERT ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION disturb();""")
    assert 'failed=2' in tick(rc=1).stdout and sql('SELECT snapshot()') == before
    sql("""DROP TRIGGER disturb ON storage_object_refs;
        CREATE CONSTRAINT TRIGGER commit_fault AFTER UPDATE ON operation_inbox DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW WHEN (NEW.operation_key='fault') EXECUTE FUNCTION fault();""")
    assert 'unconfirmed' in tick(rc=1).stderr and sql('SELECT snapshot()') == before
    sql('DROP TRIGGER commit_fault ON operation_inbox')
    for n in range(19):
        seed('page' + str(n), n + 100)
    assert 'queued=20' in tick().stdout and 'queued=1' in tick().stdout
    print('PASS pin and receipt rollback, fail-stop on ambiguous COMMIT, bounded 20+1 page', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--parent-netns', required=True)
    parser.add_argument('--c', type=Path, help='integrated backend (otherwise build a standalone driver)')
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError('requires Python assertions')
    with tempfile.TemporaryDirectory(prefix='vr-p2-auto-') as directory:
        root = Path(directory)
        env = {'PATH': PATH, 'HOME': directory}
        namespace_check(env, args.parent_netns)
        binary = args.c.resolve(strict=True) if args.c else standalone(root, env)
        db = Fixture(root, env)
        try:
            db.init()
            exercise(db, binary)
        finally:
            db.close()


if __name__ == '__main__':
    main()
