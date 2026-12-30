#!/usr/bin/env python3
"""Production CLI, disposable networkless PG18. No external services or GC."""
from concurrent.futures import ThreadPoolExecutor
import json
import select
import socket
import subprocess
from urllib.parse import quote

from outbox_publish_cleanup_resident import main
from outbox_batch_finished_isolated import seed
from outbox_publish_cleanup_isolated import event, register
from publish_cleanup_transaction_fixture import Case, Client, reconcile, snapshot


def disconnect(f, binary, env, forward):
    # A local Unix socket relay drops the third COMMIT or its response. The
    # first two transactions are the selector and durable delivery intent.
    directory = f.root / ('proxy-after' if forward else 'proxy-before')
    directory.mkdir()
    path = '.s.PGSQL.5432'
    url = f.db.replace(quote(str(f.sock), safe=''), quote(str(directory), safe=''))
    assert url != f.db
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(directory / path))
        listener.listen(1)
        listener.settimeout(5)
        with subprocess.Popen([binary, 'publish-cleanup-tick'], env=dict(env, DATABASE_URL=url),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as p:
            with listener.accept()[0] as client, socket.socket(socket.AF_UNIX) as server:
                server.settimeout(5)
                server.connect(str(f.sock / path))
                commits = 0
                while commits < 3:
                    ready = select.select([client, server], [], [], 5)[0]
                    assert ready, 'relay timeout'
                    for source in ready:
                        data = source.recv(65536)
                        assert data, 'unexpected EOF'
                        if source is client and data == b'Q\x00\x00\x00\x0bCOMMIT\0':
                            commits += 1
                            if commits == 3:
                                if forward:
                                    server.sendall(data)
                                    answer = b''
                                    while b'COMMIT\0' not in answer:
                                        chunk = server.recv(65536)
                                        assert chunk
                                        answer += chunk
                                break
                        (server if source is client else client).sendall(data)
            out, err = p.communicate(timeout=8)
            assert p.returncode == 1 and 'quarantine' in err, (out, err)


def verify(f, binary, env):
    client = Client()
    env = dict(env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true',
               VIDEOROLL_V2_C_PUBLISH_CLEANUP='true', VIDEOROLL_V2_C_OUTBOX_ADOPT='true')
    tick = 'publish-cleanup-tick'

    def run(*args, rc=0, exe=binary, **extra):
        p = subprocess.run([exe, *args], env={**env, **extra}, text=True, capture_output=True, timeout=10)
        assert p.returncode == rc, (args, p.stdout, p.stderr)
        return p.stdout

    x = Case.numbered(1)
    x.seed(f, '')
    eid, key, *_ = seed(f, flow='direct')
    f.sql(f"""UPDATE outbox_events SET status='pending', task_name=CASE WHEN id='{eid}' THEN
        'subtitle_service.push_publish_workflow_event' ELSE 'subtitle_service.cleanup_task' END;""")
    before = snapshot(f)
    run('outbox-adopt', '--quiesced', rc=1, VIDEOROLL_V2_C_OUTBOX_ADOPT='')
    assert snapshot(f) == before
    for n in [2, 0]:
        assert json.loads(run('outbox-adopt', '--quiesced'))['adopted_batch_events'] == n
    f.sql(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,status,operation_key)
        SELECT gen_random_uuid(),event_type,aggregate_type,aggregate_id,task_name,args_json,status,operation_key
        FROM outbox_events WHERE id='{eid}'""")
    run('publish-batch-finished-tick')
    run('publish-batch-finished-tick')
    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE details->>'operation_key'='{key}'") == '1'
    assert f.sql(f"SELECT count(*) FROM operation_inbox WHERE operation_key='{key}'") == '1'
    before = snapshot(f)
    run(tick, rc=1, VIDEOROLL_V2_C_PUBLISH_CLEANUP='TRUE')
    assert snapshot(f) == before
    run(tick)
    assert reconcile(client, f, x) == 'proved_original_commit'
    assert f.sql(f"SELECT owner_type FROM storage_object_refs WHERE storage_key='{x.media}'") == 'fixture-share'
    assert f.sql(f"SELECT count(*) FROM storage_workdirs WHERE task_id='{x.task}'") == '4'
    assert f.sql(f"SELECT workflow_id FROM storage_workdirs WHERE path_key='{x.path('raw')}'") == x.old
    event(f, x.task, x.batch)
    run(tick)
    assert f.sql(f"SELECT sum(attempt_count) FROM outbox_events WHERE operation_key='{x.op}'") == '1'
    f.sql(f"UPDATE operation_inbox SET result_json=jsonb_set(result_json,'{{released_refs}}','\"1\"') WHERE operation_key='{x.op}'")
    replay = event(f, x.task, x.batch)
    run(tick)
    assert f.sql(f"SELECT last_error FROM outbox_events WHERE id='{replay}'") == 'existing operation requires reconciliation'
    print('PASS 1: gated adoption, duplicate ACK, single notification and single release')

    for n, forward in [(2, True), (12, False)]:
        x = Case.numbered(n)
        x.seed(f, '')
        disconnect(f, binary, env, forward)
        assert reconcile(client, f, x) == ('proved_original_commit' if forward else 'held_for_reconciliation')
        assert f.sql(f"SELECT count(*) FROM app_settings WHERE key='c.outbox.intent.{x.op}'") == str(int(not forward))
        before = snapshot(f)
        run(tick)
        assert snapshot(f) == before
    print('PASS 2: actual disconnect before COMMIT and lost reply after COMMIT; restart never replays')

    f.sql("""CREATE FUNCTION reject_ack() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'refuse'; END $$;
        CREATE TRIGGER reject_late BEFORE UPDATE ON outbox_events FOR EACH ROW
        WHEN (OLD.last_error='late' AND NEW.status='native_completed') EXECUTE FUNCTION reject_ack();
        CREATE CONSTRAINT TRIGGER reject_commit AFTER UPDATE ON outbox_events DEFERRABLE INITIALLY DEFERRED
        FOR EACH ROW WHEN (OLD.last_error='commit' AND NEW.status='native_completed') EXECUTE FUNCTION reject_ack();""")
    for n, fault in [(3, 'late'), (4, 'commit'), (5, ''), (6, ''), (7, ''), (8, ''), (9, '')]:
        x = Case.numbered(n)
        x.seed(f, fault)
        occupy = f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status) VALUES(gen_random_uuid(),'{x.op}','foreign','unknown')"
        if n == 6:
            f.sql(occupy)
        before = snapshot(f)
        if n in (3, 4):
            run(tick, rc=1)
            assert snapshot(f) == before
        elif n == 5:
            with client.session(f) as writer:
                writer(f"BEGIN; SELECT id FROM tasks WHERE id='{x.task}' FOR UPDATE")
                run(tick, rc=1)
                assert snapshot(f) == before
                writer('ROLLBACK')
        elif n == 6:
            run(tick)
            assert f.sql(f"SELECT last_error FROM outbox_events WHERE id='{x.event}'") == 'existing operation requires reconciliation'
        else:
            # Hold the registered object until the C worker has locked the event
            # and checked the empty inbox. Release after the independent change.
            with client.session(f) as writer, ThreadPoolExecutor(max_workers=1) as worker:
                writer(f"BEGIN; SELECT 1 FROM storage_objects WHERE storage_key='{x.media}' FOR UPDATE")
                future = worker.submit(run, tick, rc=0 if n == 8 else 1)
                writer("""DO $$ BEGIN FOR i IN 1..300 LOOP
                    IF EXISTS(SELECT 1 FROM pg_locks WHERE NOT granted AND pg_backend_pid()=ANY(pg_blocking_pids(pid))) THEN RETURN; END IF;
                    PERFORM pg_sleep(0.003); END LOOP; RAISE EXCEPTION 'worker did not wait'; END $$""")
                writer({7: occupy, 8: f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{Case.numbered(1).task}','audio_wav','{x.media}')",
                        9: f"UPDATE storage_workdirs SET state='deleting',lease_until=now()+interval '1 hour' WHERE path_key='{x.path('raw')}'"}[n])
                writer('COMMIT')
                future.result()
        assert f.sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key='{x.media}'") == '3'
        assert f.sql(f"SELECT count(*) FROM storage_workdirs WHERE task_id='{x.task}'") == ('4' if n == 8 else '1')
        assert reconcile(client, f, x) == ('proved_original_commit' if n == 8 else 'held_for_reconciliation')
        if n != 8:
            f.sql(f"UPDATE outbox_events SET available_at=now()+interval '1 day' WHERE id='{x.event}'")
        print('PASS production CLI case', n)

    release = binary.with_name('videoroll-c-terminal-release')
    x = Case.numbered(20)
    x.seed(f, '')
    key = x.path('sub') + '/solo.wav'
    register(f, x.task, key, 'audio_wav')
    def terminal(rc, flag='true'):
        return run(x.task, exe=release, rc=rc, VIDEOROLL_V2_C_TERMINAL_RELEASE=flag, VIDEOROLL_V2_STANDALONE='true')
    terminal(2, '')
    f.sql("""CREATE CONSTRAINT TRIGGER reject_terminal AFTER DELETE ON storage_object_refs
          DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION reject_ack()""")
    terminal(1)
    assert f.sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key='{key}'") == '1'
    f.sql('DROP TRIGGER reject_terminal ON storage_object_refs')
    assert terminal(0).strip().endswith(': 1') and terminal(0).strip().endswith(': 0')
    assert f.sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key IN ('{x.final}','{x.media}')") == '4'
    assert f.sql(f"SELECT state='live' AND retain_until>now()+interval '59 minutes' FROM storage_objects WHERE storage_key='{key}'") == 't'
    print('PASS terminal lease, rejected COMMIT, exclusive release, shared and final retention, restart')


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError("assertions required")
    main(verify, 'vr-outbox-write-')
