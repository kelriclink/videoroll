"""Run with python3 -B tests/subtitle_agent_batch_isolated.py /path/to/videoroll-c."""
import os
from pathlib import Path
import sys
import tempfile

from knowledge_canonical_get_differential import Fixture, PATH, SERVICE_HEADER, namespace_check, start, stop
from paired_read_fixture import request
from subtitle_agent_runs_differential import P, R1, R2, R3, R4, R5, seed


def check(f, binary):
    seed(f)
    # Force sequential scans on this tiny fixture: each correlated aggregate
    # used to start a new scan, even within a single SQL round trip.
    f.sql("""CREATE ROLE batch_reader LOGIN;
        ALTER ROLE batch_reader SET enable_indexscan=off;
        ALTER ROLE batch_reader SET enable_bitmapscan=off;
        ALTER ROLE batch_reader SET default_transaction_read_only=on;
        GRANT SELECT ON translation_agent_runs, translation_agent_events, subtitle_jobs TO batch_reader;""")
    stats = "SELECT seq_scan FROM pg_stat_user_tables WHERE relname='translation_agent_events'"
    before = int(f.sql(stats))
    inst = start(binary, 'batch', True, f, db=f.db.replace('//postgres:', '//batch_reader:'))
    try:
        def get(suffix):
            status, _, rows = request(inst[2], P + suffix, {SERVICE_HEADER: f.hmac}, 'GET')
            assert status == 200, (status, rows)
            return rows

        rows = get('')
        assert [r['id'] for r in rows] == [R5, R4, R2, R3, R1]
        assert [[v['action'] for v in r['steps']] for r in rows] == [
            [], [], ['child-event'], ['original'], ['first', 'second']]
        assert get('?include_descendants=true') == rows[1:]
        assert get('/' + R1) == rows[-1]
        assert get('?limit=1&offset=3') == [rows[3]]  # nonempty steps: no scan
        assert get('?summary=true') == [dict(r, steps=[], result={}) for r in rows]
    finally:
        stop(inst, f)
    # Backend shutdown flushes its statistics. List, tree and detail each
    # read events once; the complete page and summary never read events.
    scans = int(f.sql(stats)) - before
    assert scans == 3, scans
    print('PASS PG18: 5 HTTP projections, 3 event scans')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) not in (2, 3):
        raise SystemExit('provide C binary, assertions required')
    if len(sys.argv) == 2:
        os.execvpe('unshare', ['unshare', '-mn', '--propagation', 'private', sys.executable,
                              '-B', *sys.argv, os.readlink('/proc/self/ns/net')], {'PATH': PATH})
    with tempfile.TemporaryDirectory(prefix='vr-agent-batch-') as tmp:
        env = {'PATH': PATH, 'HOME': tmp}
        namespace_check(env, sys.argv[2])
        fixture = Fixture(Path(tmp), env)
        try:
            fixture.init()
            check(fixture, Path(sys.argv[1]).resolve(strict=True))
        finally:
            fixture.close()
