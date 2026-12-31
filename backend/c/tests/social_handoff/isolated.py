#!/usr/bin/env python3
"""Exercise the actual C core against only disposable, networkless PostgreSQL."""
import argparse
import hashlib
import json
from pathlib import Path
import select
import subprocess
import sys
import tempfile
from uuid import uuid4

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

GATE = "VIDEOROLL_C_SAU_HANDOFF"
SUMMARY = "SAU submission outcome may be unknown; inspect worker and platform receipt"


def wire(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def seed(db, platform="douyin", cover=True, native=False):
    intent, task, account = [str(uuid4()) for _ in range(3)]
    folder = f"v2/render/{task}" if native else f"final/{task}"
    video = f"{folder}/video.mp4"
    image = f"{folder}/cover.jpg" if cover else None
    meta = {"title": "private-data 测试", "tags": ["one", "two"], "n": 42}
    options = {"a": True, "opts": {"z": "文", "word": None}}
    digest = hashlib.sha256(wire(dict(account=account, platform=platform, video=video,
                                      cover=image, meta=meta, options=options)).encode()).hexdigest()
    body = dict(platform=platform, task_id=task, account_id=account, meta=meta,
                video=dict(type="storage", key=video), cover=dict(type="storage", key=image) if image else None,
                batch_id=None, platform_options=options, force_retry=False)
    cover_sql = f"'{image}'" if image else "NULL"
    sql = f"""
        DELETE FROM fixture;
        INSERT INTO fixture VALUES ('{db.label}','{intent}','/sau/{platform}/publish','{wire(body)}');
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES ('{task}','local','own','rendered','rust');
        INSERT INTO accounts(id,platform,name,check_state) VALUES ('{account}','{platform}','{account}','valid');
        INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,task_id,stage,generation,
             request_json,attempt_count,max_attempts,sau_platform,sau_account_id,sau_video_key,
             sau_cover_key,sau_platform_options,sau_fingerprint)
          VALUES ('{intent}','v2:sau:intent:{intent}','queued','rust-v2','{task}','sau_publish',0,
             '{wire(meta)}',1,1,'{platform}','{account}','{video}',{cover_sql},'{wire(options)}','{digest}');
    """
    (db.root / folder).mkdir(parents=True)
    for key, kind, role in [(video, "video_final", "social_video"), (image, "cover_image", "social_cover")]:
        if key is None:
            continue
        content = kind.encode()
        sha = hashlib.sha256(content).hexdigest()
        (db.root / key).write_bytes(content)
        sql += f"""
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
              VALUES(gen_random_uuid(),'{task}','{kind}','{key}','{sha}',{len(content)});
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,retain_until)
              VALUES ('{key}','{sha}',{len(content)},now());
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
              VALUES ('{key}','v2_sau_publish','{intent}','{role}'),('{key}','task','{task}','{kind}');
        """
    db.sql(sql)
    return db.root / video, db.root / image if image else None


def snapshot(db):
    return json.loads(db.sql("""SELECT json_build_array(state,sau_job_id,external_id,external_url,
        dispatched_at IS NOT NULL,accepted_at IS NOT NULL,finished_at IS NOT NULL,last_error,attempt,
        (SELECT count(*) FROM storage_object_refs WHERE owner_type='v2_sau_publish' AND owner_id=i.id),
        (SELECT count(*) FROM storage_object_refs WHERE owner_type='task' AND owner_id=i.task_id))
        FROM vr2_social_publish_intents i JOIN fixture f ON i.id=f.intent"""))


def exercise(db, binary):
    db.sql("""ALTER DATABASE postgres SET default_transaction_isolation='repeatable read';
        ALTER DATABASE postgres SET synchronous_commit=off;
        CREATE TABLE fixture(marker text, intent uuid, path text, expected jsonb);
        CREATE FUNCTION check_fences() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
          IF current_setting('transaction_isolation') <> 'read committed' OR current_setting('synchronous_commit') <> 'on'
          THEN RAISE EXCEPTION 'transaction policy'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER fence_check BEFORE UPDATE OF status ON operation_inbox FOR EACH ROW
          WHEN (NEW.status IS DISTINCT FROM OLD.status) EXECUTE FUNCTION check_fences();
        INSERT INTO app_settings(key,value_json,version) VALUES
          ('publish.platforms','{"douyin":true,"kuaishou":true,"xiaohongshu":true}',1),
          ('workflow.global_pause','{"paused":false}',1)
        ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;""")

    def run(data=b"", status=200, mode="post", gate="true", code=0, failed_commit=False, extra_env=None):
        env = dict(db.env, VR_HANDOFF_FIXTURE_MARKER=db.label)
        env.update(extra_env or {})
        if gate is not None:
            env[GATE] = gate
        result = subprocess.run([binary, mode, str(status)], cwd=db.root, env=env, input=data,
                                capture_output=True, timeout=10)
        # The shared pool explicitly rolls back a failed COMMIT, even when
        # PostgreSQL has already ended that transaction itself.
        warning = b"WARNING:  there is no transaction in progress\n"
        assert result.returncode == code and (not result.stderr or (failed_commit and result.stderr == warning)), (
            mode, result.returncode, result.stderr)
        assert b"private-data" not in result.stdout + result.stderr
        return result.stdout.decode().strip()

    video, image = seed(db)
    before = snapshot(db)
    for gate in (None, "TRUE", "true ", "1", "false"):
        assert run(gate=gate) == "held 0"
    for mode in ("disabled", "short", "origin", "root", "none"):
        assert run(mode=mode) == "held 0"
    for sql, undo in [
        ("UPDATE app_settings SET value_json='{}' WHERE key='publish.platforms'",
         "UPDATE app_settings SET value_json='{\"douyin\":true,\"kuaishou\":true,\"xiaohongshu\":true}' WHERE key='publish.platforms'"),
        ("UPDATE app_settings SET value_json='{\"paused\":true}' WHERE key='workflow.global_pause'",
         "UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'"),
        ("UPDATE accounts SET is_active=false", "UPDATE accounts SET is_active=true"),
        ("UPDATE tasks SET status='canceled'", "UPDATE tasks SET status='rendered'"),
        ("UPDATE storage_objects SET state='deleting'", "UPDATE storage_objects SET state='live'"),
        ("UPDATE vr2_social_publish_intents SET metadata=metadata||'{\"x\":1}'::jsonb",
         "UPDATE vr2_social_publish_intents SET metadata=metadata-'x'"),
    ]:
        db.sql(sql)
        assert run() in ("held 0", "idle 0")
        db.sql(undo)
    for file in (video, image):
        data = file.read_bytes()
        file.write_bytes(b"_" * len(data))
        assert run() == "held 0"
        file.write_bytes(data)
    target = image.with_suffix(".tmp")
    image.rename(target)
    image.symlink_to(target)
    assert run() == "held 0"
    image.unlink()
    target.rename(image)
    assert snapshot(db) == before
    print("PASS opt-ins, no adapter, pause, platform, account, task, fingerprint, file and ledger checks", flush=True)

    db.sql("""CREATE FUNCTION reject_commit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
          RAISE EXCEPTION 'private-data'; END $$;
        CREATE CONSTRAINT TRIGGER no_claim_commit AFTER UPDATE ON operation_inbox
          DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION reject_commit();""")
    assert run(failed_commit=True) == "unresolved 0"
    assert snapshot(db) == before
    db.sql("DROP TRIGGER no_claim_commit ON operation_inbox")
    print("PASS failed claim COMMIT does not permit callback", flush=True)

    for index, (raw, proof, state) in enumerate([
        ("queued", {}, "accepted"), ("submitting", {}, "accepted"), ("processing", {}, "accepted"),
        ("published", {"external_id": "\t　 "}, "accepted"), ("submitted", {}, "accepted"),
        ("submitted", {"external_id": "ok"}, "submitted"),
        ("published", {"external_url": "https://fixture.invalid/video"}, "published"),
        ("failed", {}, "failed"), ("unknown", {}, "unknown"),
    ]):
        platform = ("douyin", "xiaohongshu", "kuaishou")[index % 3]
        refs = 1 if index % 2 else 2
        if index:
            seed(db, platform, cover=refs == 2, native=refs == 1)
        job = str(uuid4())
        reply = wire(dict(job_id=job, platform=platform, state=raw, **proof)).encode()
        assert run(reply) == ("unknown 1" if state == "unknown" else "recorded 1"), raw
        assert run(reply) == "idle 0"
        assert snapshot(db) == [state, job, proof.get("external_id") if state == "submitted" else None,
            proof.get("external_url"), True, True, state != "accepted", SUMMARY if state == "unknown" else None,
            1, refs if state in ("accepted", "unknown") else 0, refs], raw
    print("PASS exact wire, commit before callback, all receipt states/platforms, proof downgrade and scoped release", flush=True)

    receipt = dict(job_id=str(uuid4()), platform="douyin", state="published", external_id="ok")
    valid = wire(receipt).encode()
    for status, data in [(0, b""), (409, valid), (400, valid), (302, valid), (500, valid),
                         (200, b"{"), (200, valid + b" " * 262144), (200, b'{"state":"failed",' + valid[1:]),
                         *[(200, wire({**receipt, **change}).encode()) for change in (
                             dict(job_id="bad"), dict(platform="kuaishou"), dict(state="done"),
                             dict(platform="douyin\0other"), dict(account_id=str(uuid4())), dict(external_id=4),
                             dict(external_id="\rok\n"), dict(external_url="https://fixture.invalid\r\n"))]]:
        seed(db)
        assert run(data, status) == "unknown 1"
        assert run(valid) == "idle 0"
        assert snapshot(db) == ["unknown", None, None, None, True, False, True, SUMMARY, 1, 2, 2]
    print("PASS transport uncertainty, 4xx, redirect, 5xx, invalid/oversize response and no replay", flush=True)

    seed(db)
    db.sql("""CREATE FUNCTION stop_release() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
          RAISE EXCEPTION 'private-data'; END $$;
        CREATE TRIGGER refuse BEFORE DELETE ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION stop_release();""")
    assert run(valid) == "unresolved 1"
    assert snapshot(db) == ["dispatching", None, None, None, True, False, False, None, 1, 2, 2]
    db.sql("DROP TRIGGER refuse ON storage_object_refs")
    seed(db)
    assert run(valid, mode="lost") == "stale 1"
    assert snapshot(db) == ["dispatching", None, None, None, True, False, False, "other owner", 1, 2, 2]
    seed(db)
    run(valid, mode="crash", code=12)
    assert run(valid) == "idle 0"
    assert snapshot(db) == ["dispatching", None, None, None, True, False, False, None, 1, 2, 2]
    assert db.sql("SELECT count(*) FROM publish_jobs") == "0"
    print("PASS atomic rollback, stale owner and post-commit crash; publish_jobs untouched", flush=True)

    seed(db)
    env = dict(db.env, VR_HANDOFF_FIXTURE_MARKER=db.label, VIDEOROLL_C_SAU_HANDOFF="true")
    with subprocess.Popen([binary, "wait", "200"], cwd=db.root, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as first:
        try:
            assert select.select([first.stdout], [], [], 5)[0] and first.stdout.readline() == b"committed\n"
            assert run(valid) == "idle 0"
            assert first.communicate(valid, timeout=8) == (b"recorded 1\n", b"")
            assert first.returncode == 0
        finally:
            if first.poll() is None:
                first.kill()
    assert snapshot(db)[:2] == ["published", receipt["job_id"]]
    seed(db)
    assert run(valid) == "unknown 1"  # a job UUID cannot be linked twice
    assert snapshot(db) == ["unknown", None, None, None, True, False, True, SUMMARY, 1, 2, 2]
    foreign = str(uuid4())
    seed(db)
    db.sql(f"""INSERT INTO publish_jobs(id,task_id,platform,account_id,state)
        SELECT '{foreign}',task_id,'kuaishou',account_id,'published' FROM vr2_social_publish_intents
        WHERE id=(SELECT intent FROM fixture)""")
    assert run(wire({**receipt, "job_id": foreign}).encode()) == "unknown 1"
    assert snapshot(db) == ["unknown", None, None, None, True, False, True, SUMMARY, 1, 2, 2]
    assert db.sql(f"SELECT state FROM publish_jobs WHERE id='{foreign}'") == "published"
    print("PASS in-flight exclusion, job uniqueness, foreign ledger identity and transaction overrides", flush=True)

    bad, _ = seed(db)
    bad.write_bytes(b"changed")
    seed(db)
    db.sql("UPDATE vr2_social_publish_intents SET metadata='{\"title\":\"other\"}' WHERE id=(SELECT intent FROM fixture)")
    seed(db)
    assert run(wire({**receipt, "job_id": str(uuid4())}).encode()) == "recorded 1"
    assert snapshot(db)[0] == "published"
    assert db.sql("SELECT count(*) FROM vr2_social_publish_intents WHERE state='queued' AND dispatched_at IS NULL") == "2"
    print("PASS bounded lookahead past corrupt media and invalid fingerprint", flush=True)

    # Every invocation starts a new process: an in-memory offset cannot pass.
    db.sql("DELETE FROM operation_inbox WHERE status='queued'; DELETE FROM app_settings WHERE key='maintenance.cursor.sau_handoff'")
    missing = []
    for _ in range(8):
        file, _ = seed(db, cover=False)
        file.unlink()
        missing.append((file, db.sql('SELECT intent FROM fixture')))
    seed(db, cover=False)
    healthy_id = db.sql('SELECT intent FROM fixture')
    db.sql(f"UPDATE operation_inbox SET created_at='2000-01-01' WHERE status='queued' AND id<>'{healthy_id}';"
           f"UPDATE operation_inbox SET created_at='2001-01-01' WHERE id='{healthy_id}'")
    assert run() == 'held 0'
    assert db.sql("SELECT count(*) FROM app_settings WHERE key='maintenance.cursor.sau_handoff'") == '1'
    assert run(wire({**receipt, 'job_id': str(uuid4())}).encode()) == 'recorded 1'
    assert snapshot(db)[0] == 'published'
    assert db.sql("SELECT count(*) FROM app_settings WHERE key='maintenance.cursor.sau_handoff'") == '0'
    file, recovered = missing[0]
    file.write_bytes(b'video_final')
    # Restore the exact wire body for the recovered intent (including its key/account).
    db.sql(f"UPDATE fixture SET intent='{recovered}',expected=(SELECT jsonb_build_object('platform',sau_platform,'task_id',task_id,"
           "'account_id',sau_account_id,'video',jsonb_build_object('type','storage','key',sau_video_key),"
           "'cover',NULL,'batch_id',NULL,'meta',request_json,'platform_options',sau_platform_options,'force_retry',false)"
           f" FROM operation_inbox WHERE id='{recovered}')")
    assert run(wire({**receipt, 'job_id': str(uuid4())}).encode()) == 'recorded 1'
    assert snapshot(db)[0] == 'published'
    print('PASS eight missing files do not starve the ninth; timestamp/UUID cursor persists and wraps to recovered media', flush=True)

    db.sql("DELETE FROM operation_inbox WHERE status='queued'; DELETE FROM app_settings WHERE key='maintenance.cursor.sau_handoff'")
    slow, _ = seed(db, cover=False)
    slow_id = db.sql('SELECT intent FROM fixture')
    seed(db, cover=False)
    db.sql(f"UPDATE operation_inbox SET created_at='2000-01-01' WHERE id='{slow_id}'")
    shim = db.root / 'slow.so'
    subprocess.run(['cc', '-shared', '-fPIC', str(Path(__file__).with_name('slow_read.c')),
                    '-ldl', '-o', str(shim)], check=True)
    assert run(extra_env={'LD_PRELOAD': str(shim), 'VR_SLOW_TARGET': str(slow)}) == 'held 0'
    assert json.loads(db.sql("SELECT value_json FROM app_settings WHERE key='maintenance.cursor.sau_handoff'"))['id'] == slow_id
    assert run(wire({**receipt, 'job_id': str(uuid4())}).encode()) == 'recorded 1'
    assert snapshot(db)[0] == 'published'
    assert db.sql(f"SELECT status,attempt_count,sau_dispatched_at IS NULL FROM operation_inbox WHERE id='{slow_id}'") == 'queued|1|t'
    print('PASS first hash exhausts shared budget; only checked row advances and next process dispatches healthy media', flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("requires Python assertions")
    with tempfile.TemporaryDirectory(prefix="vr-handoff-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            exercise(fixture, args.driver.resolve(strict=True))
        finally:
            fixture.close()
