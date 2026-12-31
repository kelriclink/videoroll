#!/usr/bin/env python3
"""unshare -n python3 tests/bili_p2_lease.py /path/to/debug-build"""
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import sys
import tempfile

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')
import bilibili_p2_admission_differential as admission
import source_recovery_differential as pg


def run(root, build):
    driver = root/'lease'
    subprocess.run(['cc', '-std=c17', '-Wall', '-Wextra', '-Werror', '-Iinclude',
                    'tests/bili_p2_lease_fixture.c', '-Wl,--wrap=vr_bili_wire_owner_draft',
                    '-Wl,--wrap=vr_bili_wire_upload_draft', '-L'+str(build), '-Wl,--start-group',
                    '-lvr_services', '-lvr_json', '-lvr_yyjson', '-lvr_auth', '-lvr_db', '-lvr_crypto',
                    '-lvr_storage', '-lvr_app', '-Wl,--end-group', '-lpq', '-lcurl', '-lcrypto',
                    '-licuuc', '-lm', '-pthread', '-o', driver], cwd=Path(__file__).resolve().parents[1],
                   check=True, timeout=60)
    db = admission.init(root)
    # Advance only this disposable cluster's SQL clocks, never host time.
    pg.sql("""CREATE SCHEMA fixture;
        CREATE TABLE fixture.clock(elapsed interval);
        INSERT INTO fixture.clock VALUES(interval '0');
        CREATE TABLE fixture.renewals(beat timestamptz);
        CREATE FUNCTION fixture.record() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN INSERT INTO fixture.renewals VALUES(NEW.p2_claimed_at); RETURN NEW; END $$;
        CREATE TRIGGER record_heartbeat AFTER UPDATE OF p2_claimed_at ON operation_inbox
          FOR EACH ROW WHEN (NEW.p2_state='uploading') EXECUTE FUNCTION fixture.record();
        ALTER DATABASE postgres SET search_path=fixture,pg_catalog,public;""")
    for clock in ('now', 'clock_timestamp', 'statement_timestamp'):
        pg.sql(f"CREATE FUNCTION fixture.{clock}() RETURNS timestamptz LANGUAGE sql AS $$ "
               f"SELECT pg_catalog.{clock}()+elapsed FROM fixture.clock $$")
    media = b'fixture video only'
    for aid, mode, expected in [(1001, 'live', 'published|1|42'), (1002, 'expired', 'unknown|1|'),
                                (1003, 'replaced', 'uploading|2|')]:
        task, pub, dub, key = admission.seed(aid)
        file = root/key
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(media)
        pg.sql(f"""TRUNCATE fixture.renewals;
            DELETE FROM app_settings WHERE key LIKE 'runtime.bilibili.throttle.%';
            UPDATE storage_objects SET checksum_sha256='{sha256(media).hexdigest()}',size_bytes={len(media)}
              WHERE storage_key='{key}';
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
              VALUES('{key}','native_bilibili_p2','{pub}','p2_video');
            UPDATE vr2_workflows SET configuration='{{"bilibili_direct_v1":true}}'
              WHERE task_id='{task}' AND current_stage='publish';
            UPDATE operation_inbox SET p2_dubbing_job_id='{dub}',p2_aid={aid},p2_output_video_key='{key}',
              p2_title='P2 fixture',p2_state='queued',p2_attempt=1,p2_created_at=now(),
              result_json=result_json||'{{"publication_binding":{{"credential_sha256":"{'a'*64}"}}}}'::jsonb
              WHERE id='{pub}';""")
        subprocess.run([driver, root, mode], env={'DATABASE_URL': db}, timeout=15, check=True)
        result = pg.sql(f"SELECT p2_state,p2_attempt,p2_uploaded_cid FROM operation_inbox WHERE id='{pub}'")
        assert result == expected, (mode, result)
        print('PASS P2', mode, result)


if __name__ == '__main__':
    assert len(pg.sh('ip', '-o', 'link', 'show').splitlines()) == 1 and not pg.sh('ip', 'route', 'show')
    with tempfile.TemporaryDirectory(prefix='vr-p2-lease-') as tmp:
        try:
            run(Path(tmp), Path(sys.argv[1]).resolve())
        finally:
            if pg.created:
                pg.sh('docker', 'rm', '-f', '-v', pg.CONTAINER)
