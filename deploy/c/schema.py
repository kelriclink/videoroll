"""PG18 upgrade gate. Only 'apply' writes; never call from API/worker startup."""
import argparse
from hashlib import sha384
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[2]
FILES = sorted((ROOT / 'rust/migrations').glob('*.sql'))
BASE = 20261205000043
TARGET = [20261231000161, 20261231000162, 20261231000163]


def version(path):
    return int(path.stem.split('_', 1)[0])


def checksum(path):
    return "decode('%s','hex')" % sha384(path.read_bytes()).hexdigest()


def ensure(expr, message):
    return f"DO $$ BEGIN IF ({expr}) IS NOT TRUE THEN RAISE EXCEPTION '{message}'; END IF; END $$;\n"


def script(mode):
    if len(FILES) != 46 or version(FILES[42]) != BASE or list(map(version, FILES[43:])) != TARGET:
        raise ValueError('expected SQLx baseline 43 and only migrations 161–163; review new migrations')
    sql = "SET search_path=public; SET lock_timeout='5s'; SET statement_timeout='30min';\n"
    sql += ("SELECT pg_advisory_lock(hashtext('videoroll:c:schema'));\n" if mode == 'apply'
            else 'BEGIN READ ONLY;\n')
    sql += ensure("current_setting('server_version_num')::int / 10000 = 18", 'expected PostgreSQL 18')
    expected = ','.join(f'({version(p)},{checksum(p)})' for p in FILES)
    sql += ensure(f"""NOT EXISTS (SELECT FROM (VALUES {expected}) e(version,checksum)
        FULL JOIN _sqlx_migrations m USING(version)
        WHERE e.version IS NULL OR (m.version IS NULL AND e.version <= {BASE}) OR
          (m.version IS NOT NULL AND (NOT m.success OR m.checksum IS DISTINCT FROM e.checksum)))""",
                  'unknown, missing, failed or modified SQLx migration')
    sql += """SELECT t.id,t.status,t.source_type,t.source_url,t.source_license,t.source_proof_url,
        t.stopped_status,t.priority,t.created_by,t.error_code,t.error_message,t.retry_count,t.created_at,
        t.updated_at,t.runtime_owner,s.key,s.value_json,p.task_id,p.id,p.platform,p.state,p.upload_active,
        p.upload_progress,p.updated_at,j.workflow_id,j.stage,j.state,w.task_id,a.storage_key,a.task_id
        FROM tasks t,app_settings s,publish_jobs p,vr2_jobs j,vr2_workflows w,assets a LIMIT 0;
        SELECT current_database(),max(version) AS applied FROM _sqlx_migrations;
    """
    if mode == 'check':
        return sql + 'COMMIT;'
    if mode == 'apply':
        # Autocommit is essential for CREATE INDEX CONCURRENTLY. If interrupted,
        # re-run idempotent DDL; do not mark anything applied until verified.
        sql += '\n'.join(p.read_text() for p in FILES[43:]) + '\nBEGIN;\n'
    for name, spec in [('ix_tasks_created_id', 'created_at DESC, id DESC'),
                       ('ix_tasks_status_created_at', 'status, created_at')]:
        sql += ensure(f"""EXISTS (SELECT FROM pg_index WHERE indexrelid=to_regclass('{name}')
            AND indisvalid AND indisready AND pg_get_indexdef(indexrelid)=
            'CREATE INDEX {name} ON public.tasks USING btree ({spec})')""", f'invalid or wrong {name}')
    sql += ensure("""(SELECT count(*)=6 FROM pg_attribute WHERE attrelid='task_media_summary'::regclass
        AND NOT attisdropped AND (attname,atttypid,attnotnull) IN
        (('task_id','uuid'::regtype,true),('storage_key','text'::regtype,true),('title','text'::regtype,false),
         ('author','text'::regtype,false),('duration_seconds','integer'::regtype,false),('thumbnail_url','text'::regtype,false)))
        AND EXISTS (SELECT FROM pg_constraint WHERE conrelid='task_media_summary'::regclass
          AND pg_get_constraintdef(oid)='PRIMARY KEY (task_id)')
        AND EXISTS (SELECT FROM pg_constraint WHERE conrelid='task_media_summary'::regclass
          AND convalidated AND pg_get_constraintdef(oid)='FOREIGN KEY (task_id) REFERENCES tasks(id) ON DELETE CASCADE')
        AND has_table_privilege('task_media_summary','SELECT') AND has_table_privilege('task_media_summary','INSERT')
        AND has_table_privilege('task_media_summary','UPDATE')""", 'invalid task_media_summary or privileges')
    if mode == 'apply':
        for path in FILES[43:]:
            description = path.stem.split('_', 1)[1].replace('_', ' ')
            sql += f"""INSERT INTO _sqlx_migrations(version,description,success,checksum,execution_time)
                VALUES ({version(path)},'{description}',true,{checksum(path)},0) ON CONFLICT(version) DO NOTHING;\n"""
    sql += ensure('SELECT count(*)=46 FROM _sqlx_migrations', 'SQLx ledger incomplete')
    return sql + 'COMMIT;'


def run(mode, container, user, database):
    subprocess.run(['docker', 'exec', '-i', container, 'psql', '-Xq', '-v', 'ON_ERROR_STOP=1',
                    '-U', user, '-d', database], input=script(mode), text=True, check=True)
    print(f'PASS {mode}: {container}/{database}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('check', 'apply', 'verify'))
    for arg in ('container', 'user', 'database'):
        parser.add_argument('--' + arg, required=True)
    run(**vars(parser.parse_args()))
