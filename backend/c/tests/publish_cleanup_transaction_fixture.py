#!/usr/bin/env python3
"""Database-only transaction rehearsal; never a worker, GC entry point or deployment artifact."""
import ctypes as c
from contextlib import contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from publish_cleanup_event_audit import AS_OF, CLOCK, DUE, FINISH, snapshot
from publish_cleanup_storage_audit import BASE, HOUR, KEEP, LATER, SHA, uid


class SqlError(Exception):
    def __init__(self, state, message):
        super().__init__(f'{state}: {message}')
        self.state = state


class UnknownCommit(Exception):
    pass


class Client:
    # libpq connects by the pinned disposable Unix socket; only synthetic SQL is accepted here.
    def __init__(self):
        self.lib = c.CDLL('libpq.so.5')
        for name, result, args in [
            ('PQconnectdb', c.c_void_p, [c.c_char_p]), ('PQstatus', c.c_int, [c.c_void_p]),
            ('PQfinish', None, [c.c_void_p]), ('PQexec', c.c_void_p, [c.c_void_p, c.c_char_p]),
            ('PQresultStatus', c.c_int, [c.c_void_p]), ('PQclear', None, [c.c_void_p]),
            ('PQcmdStatus', c.c_char_p, [c.c_void_p]),
            ('PQntuples', c.c_int, [c.c_void_p]), ('PQnfields', c.c_int, [c.c_void_p]),
            ('PQgetvalue', c.c_char_p, [c.c_void_p, c.c_int, c.c_int]),
            ('PQresultErrorField', c.c_char_p, [c.c_void_p, c.c_int]),
        ]:
            func = getattr(self.lib, name)
            func.restype, func.argtypes = result, args

    @contextmanager
    def session(self, fixture):
        assert fixture.container and fixture.inspect() == fixture.container
        assert (fixture.sock / '.s.PGSQL.5432').is_socket()
        q = self.lib
        conn = q.PQconnectdb((f'host={fixture.sock} port=5432 user=postgres dbname=postgres '
                         'connect_timeout=3').encode())
        try:
            assert conn and q.PQstatus(conn) == 0, 'fixture socket connection failed'

            def sql(statement):
                res = q.PQexec(conn, statement.encode())
                if not res:
                    raise SqlError('', 'no result from fixture connection')
                try:
                    status = q.PQresultStatus(res)
                    if status not in (1, 2):  # PGRES_COMMAND_OK, PGRES_TUPLES_OK
                        def field(key):
                            return (q.PQresultErrorField(res, ord(key)) or b'').decode()
                        raise SqlError(field('C'), field('M'))
                    if statement == 'COMMIT' and q.PQcmdStatus(res) != b'COMMIT':
                        raise SqlError('', 'COMMIT tag absent')
                    return [tuple(q.PQgetvalue(res, i, j).decode() for j in range(q.PQnfields(res)))
                            for i in range(q.PQntuples(res))]
                finally:
                    q.PQclear(res)

            sql("SET statement_timeout='4s'; SET lock_timeout='400ms'; SET TIME ZONE 'UTC'")
            sql("SET idle_in_transaction_session_timeout='12s'")
            yield sql
        finally:
            if conn:
                q.PQfinish(conn)


@dataclass(frozen=True)
class Case:
    task: str
    batch: str
    event: str
    old: str
    newest: str

    @classmethod
    def numbered(cls, n):
        return cls(*(uid(n * 100 + i) for i in range(1, 6)))

    @property
    def op(self):
        return f'publish-cleanup:{self.batch}'

    def path(self, category):
        return f'v2/{category}/{self.task}'

    @property
    def media(self):
        return self.path('raw') + '/audio.wav'

    @property
    def final(self):
        return self.path('render') + '/final.mp4'

    def seed(self, f, fault):
        t, b, e, old, new = self.task, self.batch, self.event, self.old, self.newest
        f.sql(f"""BEGIN;
          INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
            VALUES('{t}','local','own','published','rust');
          INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at)
            VALUES('{b}','{t}','succeeded','[{{"platform":"bilibili"}}]',{FINISH});
          INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,status,operation_key,available_at,last_error)
            VALUES('{e}','publish.cleanup','publish_batch','{b}','rust.publish.cleanup',
              jsonb_build_object('args',jsonb_build_array('{t}','{b}')), 'native_pending','{self.op}',{DUE},NULLIF('{fault}',''));
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
            VALUES('{old}','{t}',1,'succeeded','cleanup'),('{new}','{t}',2,'succeeded','cleanup');
          INSERT INTO assets(id,task_id,kind,storage_key) VALUES
            (gen_random_uuid(),'{t}','audio_wav','{self.media}'),(gen_random_uuid(),'{t}','video_final','{self.final}');
          INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,retain_until,manual_hold_until) VALUES
            ('{self.media}','{SHA}',20,{DUE},'{LATER}'),('{self.final}','{SHA}',20,{DUE},NULL);
          INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES
            ('{self.media}','task','{t}','audio'),('{self.media}','workflow','{old}','audio'),
            ('{self.media}','fixture-share','{t}','other'),('{self.final}','task','{t}','final');
          INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at) VALUES
            ('{self.path('raw')}','{t}','{old}','{KEEP}'); COMMIT;""")


EVENT_SQL = (BASE / 'publish_cleanup_event_audit.sql').read_text().strip().removesuffix(';')
STORAGE_SQL = (BASE / 'publish_cleanup_storage_audit.sql').read_text()


def prepare(sql):
    sql('PREPARE audit(uuid,timestamptz) AS WITH event_audit AS MATERIALIZED (' + EVENT_SQL + '), ' + STORAGE_SQL)


def audit(sql, case):
    return json.loads(sql(f"EXECUTE audit('{case.event}',{AS_OF})")[0][0])


def lock_event(sql, x):
    for table, identifier, scope in [('tasks', x.task, ''),
            ('publish_batches', x.batch, f" AND task_id='{x.task}'"),
            ('outbox_events', x.event, f" AND operation_key='{x.op}'")]:
        if sql(f"SELECT id FROM {table} WHERE id='{identifier}'{scope} FOR UPDATE NOWAIT") != [(identifier,)]:
            return False
    return True


def commit(sql, lose_result):
    try:
        sql('COMMIT')
    except SqlError as err:
        if err.state == 'P0001' and str(err).endswith('fixture rejects deferred outbox'):
            return 'deferred_commit_rejected'
        raise UnknownCommit() from err
    if lose_result:
        # The application receives no outcome. This is above libpq, not a wire fault.
        raise UnknownCommit()
    return 'committed'


def run(sql, x, *, after_event=None, before_receipt=None, lose_result=False):
    # attempt closes the dedicated connection, rolling back any still-open transaction.
    sql('BEGIN ISOLATION LEVEL READ COMMITTED')
    try:
        if not lock_event(sql, x):
            return 'held_identity'
        gate = audit(sql, x)
        if gate['storage_status'] != 'snapshot_only':
            return gate['event']['reason'] if gate['storage_status'] == 'event_ineligible' else gate['storage_status']
        if after_event:
            after_event()
        # Deliberately broad, fixture-only fence for cross-task business-row phantoms.
        # Conflicts fail the entire attempt; do not carry this table fence into production.
        sql('LOCK TABLE assets, subtitles IN SHARE MODE NOWAIT')
        for row in gate['objects']:  # already ordered by key in C collation
            key = row['storage_key']
            assert key in {x.media, x.final}, 'only fixed synthetic keys can enter rehearsal'
            sql(f"SELECT storage_key FROM storage_objects WHERE storage_key='{key}' FOR UPDATE NOWAIT")
            sql(f"SELECT storage_key FROM storage_object_refs WHERE storage_key='{key}' FOR UPDATE NOWAIT")
        fresh = audit(sql, x)
        if fresh['storage_status'] != 'snapshot_only':
            return fresh['event']['reason'] if fresh['storage_status'] == 'event_ineligible' else fresh['storage_status']
        assert {o['storage_key'] for o in fresh['objects']} <= {r['storage_key'] for r in gate['objects']}
        candidates = [o for o in fresh['objects'] if o['decision'] == 'reference_candidate']
        result = {'status': 'scheduled', 'task_id': x.task, 'publish_batch_id': x.batch, 'released_refs': len(candidates)}
        if before_receipt:
            before_receipt()
        # Claim the exact key before effects; another receipt never authorizes this attempt.
        inserted = sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,result_json,request_json,completed_at)
            VALUES(gen_random_uuid(),'{x.op}','rust-publish-batch','completed','{json.dumps(result)}',
                   jsonb_build_object('outbox_event_id','{x.event}'),{AS_OF})
            ON CONFLICT(operation_key) DO NOTHING RETURNING operation_key""")
        if inserted != [(x.op,)]:
            return 'held_receipt_collision'
        for o in candidates:
            key = o['storage_key']
            assert key == x.media
            deleted = sql(f"""DELETE FROM storage_object_refs r WHERE r.storage_key='{key}' AND (
              (r.owner_type='task' AND r.owner_id='{x.task}') OR (r.owner_type='workflow' AND EXISTS(
               SELECT 1 FROM vr2_workflows w WHERE w.id=r.owner_id AND w.task_id='{x.task}'
               AND w.state IN ('succeeded','failed','canceled')))) RETURNING owner_type,owner_id::text,role""")
            if len(deleted) != o['candidate_refs']:
                return 'held_changed_refs'
            assert sql(f"""UPDATE storage_objects SET retain_until=GREATEST(retain_until,manual_hold_until,{AS_OF}+interval '1 hour'),
               updated_at={AS_OF} WHERE storage_key='{key}' AND state='live'
               RETURNING retain_until='{o['projected_min_retain_until']}'::timestamptz""") == [('t',)]
        for d in fresh['workdirs']:
            if d['decision'] not in {'registration_candidate', 'extension_candidate'}:
                continue
            path, workflow = d['path_key'], d['workflow_id']
            assert path in {x.path(p) for p in ('raw', 'sub', 'render', 'dubbing')} and workflow in {x.old, x.newest}
            # Separate INSERT/UPDATE makes a changed/missing row conservative instead of rebinding it.
            if d['decision'] == 'registration_candidate':
                rows = sql(f"""INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at,updated_at)
                    VALUES('{path}','{x.task}','{workflow}',{AS_OF}+interval '1 hour',{AS_OF})
                    ON CONFLICT(path_key) DO NOTHING RETURNING path_key""")
            else:
                rows = sql(f"""UPDATE storage_workdirs SET due_at=GREATEST(due_at,{AS_OF}+interval '1 hour'),updated_at={AS_OF}
                    WHERE path_key='{path}' AND task_id='{x.task}' AND workflow_id='{workflow}' AND state='retained'
                    AND (lease_until IS NULL OR lease_until<={AS_OF}) RETURNING path_key""")
            if rows != [(path,)]:
                return 'held_changed_workdir'
        assert sql(f"""UPDATE publish_batches SET cleanup_enqueued_at={AS_OF},cleanup_delivery_version=2,updated_at={AS_OF}
            WHERE id='{x.batch}' AND task_id='{x.task}' AND cleanup_enqueued_at IS NULL RETURNING id""") == [(x.batch,)]
        assert sql(f"""UPDATE outbox_events SET status='native_completed',attempt_count=attempt_count+1,delivered_at={AS_OF},
            updated_at={AS_OF},last_error=NULL,lease_owner=NULL,lease_until=NULL WHERE id='{x.event}'
            AND operation_key='{x.op}' AND status='native_pending' RETURNING id""") == [(x.event,)]
        return commit(sql, lose_result)
    except UnknownCommit:
        # No rollback-as-proof and no retry. Caller may only open a fresh read-only reconciliation.
        return 'commit_unknown'
    except SqlError as err:
        if err.state == '55P03':
            return 'held_lock_conflict'
        if err.state == 'P0001' and str(err).endswith('fixture rejects late outbox'):
            return 'late_statement_rejected'
        raise


def attempt(client, f, x, **fault):
    with client.session(f) as sql:
        prepare(sql)
        return run(sql, x, **fault)


def reconcile(client, f, x):
    # Call only after the original attempt is closed. No match is a hold, not permission to replay.
    with client.session(f) as sql:
        sql('BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY')
        row, = sql(f"""SELECT COALESCE(
          i.runtime_engine='rust-publish-batch' AND i.status='completed' AND isfinite(i.completed_at)
          AND i.request_json=jsonb_build_object('outbox_event_id','{x.event}')
          AND i.result_json->>'status'='scheduled'
          AND i.result_json->'task_id'=to_jsonb(b.task_id)
          AND i.result_json->'publish_batch_id'=to_jsonb(b.id)
          AND jsonb_typeof(i.result_json->'released_refs')='number'
          AND (i.result_json->>'released_refs') ~ '^[0-9]+$'
          AND e.status='native_completed' AND e.attempt_count=1 AND e.delivered_at=i.completed_at
          AND e.updated_at=i.completed_at AND e.lease_owner IS NULL AND e.lease_until IS NULL
          AND e.heartbeat_at IS NULL AND e.last_error IS NULL
          AND e.event_type='publish.cleanup' AND e.aggregate_type='publish_batch'
          AND e.task_name='rust.publish.cleanup' AND e.aggregate_id=b.id::text AND e.operation_key=i.operation_key
          AND e.args_json->'args'=jsonb_build_array(b.task_id,b.id)
          AND b.cleanup_delivery_version=2 AND b.cleanup_enqueued_at=i.completed_at
          AND b.updated_at=i.completed_at, false),
          pg_current_xact_id_if_assigned() IS NULL, current_setting('transaction_read_only')
        FROM (VALUES(1)) anchor(n) LEFT JOIN operation_inbox i ON i.operation_key='{x.op}'
          LEFT JOIN outbox_events e ON e.id='{x.event}'
          LEFT JOIN publish_batches b ON b.id='{x.batch}' AND b.task_id='{x.task}'""")
        matched, unassigned, read_only = row
        assert (unassigned, read_only) == ('t', 'on')
        sql('COMMIT')
        return 'proved_original_commit' if matched == 't' else 'held_for_reconciliation'


def scoped_rows(f, table, predicate):
    return json.loads(f.sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(r) ORDER BY to_jsonb(r)::text),'[]') FROM {table} r WHERE {predicate}"))


def check_committed(f, x, media_before, dir_before, refs_before, *, shared=False):
    scope = f"storage_key IN ('{x.media}','{x.final}')"
    expected = [r for r in refs_before if shared or r['storage_key'] == x.final or r['owner_type'] == 'fixture-share']
    assert scoped_rows(f, 'storage_object_refs', scope) == expected
    for r in media_before:
        if not shared and r['storage_key'] == x.media:
            r.update(retain_until=LATER, updated_at=CLOCK)
    assert scoped_rows(f, 'storage_objects', scope) == media_before
    dirs = scoped_rows(f, 'storage_workdirs', f"task_id='{x.task}'")
    assert len(dirs) == 4
    assert {r['path_key'] for r in dirs} == {x.path(p) for p in ('raw', 'render', 'sub', 'dubbing')}
    for r in dirs:
        assert r['state'] == 'retained' and r['lease_until'] is None
        if r['path_key'] == x.path('raw'):
            assert r == {**dir_before, 'updated_at': CLOCK}
        else:
            assert r['due_at'] == HOUR and r['workflow_id'] == x.newest
    receipts = scoped_rows(f, 'operation_inbox', f"operation_key='{x.op}'")
    assert len(receipts) == 1 and receipts[0]['result_json'] == {
        'status': 'scheduled', 'task_id': x.task, 'publish_batch_id': x.batch, 'released_refs': 0 if shared else 1}


def verify(client, f):
    f.sql("""CREATE FUNCTION reject_fixture_outbox() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION USING MESSAGE=OLD.last_error; END; $$;
        CREATE TRIGGER fixture_late BEFORE UPDATE ON outbox_events FOR EACH ROW
          WHEN (OLD.last_error='fixture rejects late outbox' AND NEW.status='native_completed')
          EXECUTE FUNCTION reject_fixture_outbox();
        CREATE CONSTRAINT TRIGGER fixture_deferred AFTER UPDATE ON outbox_events
          DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
          WHEN (OLD.last_error='fixture rejects deferred outbox' AND NEW.status='native_completed')
          EXECUTE FUNCTION reject_fixture_outbox();""")
    other = uid(9999)
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{other}','local','own','published','rust')")
    sentinel = f.root / 'synthetic-media-sentinel'
    sentinel.write_bytes(b'synthetic media: do not open from rehearsal ledger')

    def fingerprint():
        st = sentinel.stat()
        return (st.st_ino, st.st_mtime_ns, sentinel.read_bytes())

    original = fingerprint()
    for n, mode, fault in [(1, 'committed', ''), (2, 'commit_unknown', ''),
                           (3, 'late_statement_rejected', 'fixture rejects late outbox'),
                           (4, 'deferred_commit_rejected', 'fixture rejects deferred outbox'),
                           (5, 'held_lock_conflict', ''), (6, 'operation_requires_reconciliation', ''),
                           (7, 'held_receipt_collision', ''), (8, 'committed', ''),
                           (9, 'held_changed_workdir', '')]:
        x = Case.numbered(n)
        x.seed(f, fault)
        scope = f"storage_key IN ('{x.media}','{x.final}')"
        refs_before = scoped_rows(f, 'storage_object_refs', scope)
        media_before = scoped_rows(f, 'storage_objects', scope)
        dir_before, = scoped_rows(f, 'storage_workdirs', f"task_id='{x.task}'")
        assets_before = scoped_rows(f, 'assets', f"task_id='{x.task}'")
        before, concurrent = snapshot(f), []

        def occupy():
            with client.session(f) as writer:
                writer(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status) VALUES(gen_random_uuid(),'{x.op}','fixture-foreign','unknown')")
            concurrent.append(snapshot(f))

        def share_media():
            with client.session(f) as writer:
                writer(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{other}','audio_wav','{x.media}')")

        def claim_dir():
            with client.session(f) as writer:
                assert writer(f"""UPDATE storage_workdirs SET state='deleting',due_at={DUE},lease_until='{HOUR}'
                    WHERE path_key='{x.path('raw')}' AND state='retained' RETURNING path_key""") == [(x.path('raw'),)]
            concurrent.append(snapshot(f))

        if n == 5:
            with client.session(f) as writer:
                writer('BEGIN')
                writer(f"SELECT id FROM tasks WHERE id='{x.task}' FOR UPDATE")
                writer(f"UPDATE outbox_events SET available_at='{HOUR}' WHERE id='{x.event}'")
                assert attempt(client, f, x) == mode
                assert snapshot(f) == before
                writer('COMMIT')
            before = snapshot(f)
            assert attempt(client, f, x) == 'event_not_due'
        else:
            observed = attempt(client, f, x, lose_result=n == 2,
                               after_event={6: occupy, 8: share_media}.get(n),
                               before_receipt={7: occupy, 9: claim_dir}.get(n))
            assert observed == mode, (n, mode, observed)

        if n in {1, 2, 8}:
            check_committed(f, x, media_before, dir_before, refs_before, shared=n == 8)
            assert scoped_rows(f, 'assets', f"task_id='{x.task}'") == assets_before
            expected = 'proved_original_commit'
        else:
            assert snapshot(f) == (concurrent[0] if concurrent else before), n
            expected = 'held_for_reconciliation'
        current = snapshot(f)
        assert reconcile(client, f, x) == reconcile(client, f, x) == expected, n
        if n == 1:  # Already-completed entry, not a replay of the unknown attempt.
            assert attempt(client, f, x) == 'not_native_pending_cleanup'
        assert snapshot(f) == current and fingerprint() == original, n
        print(f'PASS case {n}: {mode}; {expected}')

    # Isolate three bad proofs in an already-verified, known-commit scenario; never revisit case 2.
    x = Case.numbered(1)
    known = snapshot(f)
    for wrong, restore in [
        (f"UPDATE operation_inbox SET request_json=jsonb_build_object('outbox_event_id','{uid(9998)}') WHERE operation_key='{x.op}'",
         f"UPDATE operation_inbox SET request_json=jsonb_build_object('outbox_event_id','{x.event}') WHERE operation_key='{x.op}'"),
        (f"UPDATE operation_inbox SET result_json=jsonb_set(result_json,'{{released_refs}}',to_jsonb('1'::text)) WHERE operation_key='{x.op}'",
         f"UPDATE operation_inbox SET result_json=jsonb_set(result_json,'{{released_refs}}',to_jsonb(1)) WHERE operation_key='{x.op}'"),
        (f"UPDATE publish_batches SET cleanup_enqueued_at=NULL WHERE id='{x.batch}'",
         f"UPDATE publish_batches SET cleanup_enqueued_at={AS_OF} WHERE id='{x.batch}'"),
    ]:
        f.sql(wrong)
        damaged = snapshot(f)
        assert damaged != known and reconcile(client, f, x) == 'held_for_reconciliation'
        assert snapshot(f) == damaged
        f.sql(restore)
        assert snapshot(f) == known and reconcile(client, f, x) == 'proved_original_commit'
    print('PASS three mismatched/partial proofs held without changes')


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    env = {'PATH': PATH, 'LC_ALL': 'C'}
    if len(sys.argv) == 1:
        os.execvpe('unshare', ['unshare', '-mn', '--propagation', 'private', '--', sys.executable,
                   '-B', str(Path(__file__).resolve()), os.readlink('/proc/self/ns/net'),
                   os.readlink('/proc/self/ns/mnt')], env)
    assert len(sys.argv) == 3 and os.readlink('/proc/self/ns/mnt') != sys.argv[2]
    assert dict(os.environ) == env
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='vr-publish-cleanup-txn-', dir='/tmp') as tmp:
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(Client(), f)
        except subprocess.CalledProcessError as err:
            raise RuntimeError(f'fixture command failed ({err.returncode}): {(err.stderr or "")[:1500]}') from None
        finally:
            f.close()


if __name__ == '__main__':
    main()
