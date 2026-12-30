"""Run identical requests against two independent clones of a disposable PG18 DB."""
import argparse
from contextlib import ExitStack, contextmanager
import http.client
import json
import os
from pathlib import Path
import sys
import tempfile

from knowledge_canonical_get_differential import (
    API_HEADER, SERVICE_HEADER, Fixture, PATH, command, namespace_check, start, stop, wire,
)


class Side:
    def __init__(self, f, stack, name, binary, settings, seeded_jobs):
        self.queues = [0, seeded_jobs, seeded_jobs, 0, 0]
        self.f, self.name = f, name
        f.sql(f'CREATE DATABASE {name} TEMPLATE postgres')
        db = f.db.replace('/postgres?', f'/{name}?')
        assert db != f.db
        self.ports = {}
        for service in ([False, True] if settings else [False]):
            label = name + ('-subtitle' if service else '')
            inst = start(binary, label, service, f, db=db, settings_fixture=settings)
            stack.callback(stop, inst, f)
            self.ports[service] = inst[2]
        self.runtime = f.root / name / 'runtime'

    def sql(self, statement):
        return command(self.f.docker('exec', self.f.container, 'psql', '-U', 'postgres',
                                     '-d', self.name, '-Atq', '-v', 'ON_ERROR_STOP=1', '-c', statement), self.f.env)

    def state(self, extra):
        result = json.loads(self.sql(f"""SELECT jsonb_build_object(
            'settings',(SELECT jsonb_object_agg(key,jsonb_build_array(value_json,version)) FROM app_settings),
            'queues',jsonb_build_array((SELECT count(*) FROM outbox_events),(SELECT count(*) FROM vr2_jobs),
                (SELECT count(*) FROM operation_inbox),(SELECT count(*) FROM subtitle_jobs),
                (SELECT count(*) FROM dubbing_jobs)), 'extra',({extra}))"""))
        assert result['queues'] == self.queues, result['queues']
        config = self.runtime / 'videoroll-control.json'
        if config.exists():
            result['runtime'] = json.loads(config.read_text())
        return result

    def http(self, path, body, auth, method):
        service = path.startswith('/subtitle/')
        headers = {'Content-Type': 'application/json'}
        if auth:
            headers.update({SERVICE_HEADER: self.f.hmac} if service else {API_HEADER: self.f.token})
        conn = http.client.HTTPConnection('127.0.0.1', self.ports[service], timeout=10)
        try:
            conn.request(method, path, None if body is None else json.dumps(body), headers)
            r = conn.getresponse()
            data = r.read(1048577)
            assert len(data) <= 1048576 and not r.getheader('Location')
            media = r.getheader('Content-Type')
            return [r.status, media, json.loads(data) if media == 'application/json' else data.decode()]
        finally:
            conn.close()


def numbers(value):
    if isinstance(value, float) and value.is_integer():
        return int(value)
    if isinstance(value, dict):
        return {k: numbers(v) for k, v in value.items()}
    if isinstance(value, list):
        return list(map(numbers, value))
    return value


class Pair:
    count = 0

    def __init__(self, sides, extra, normalize):
        self.sides, self.extra, self.normalize = sides, extra, normalize
        self.last = self.state()

    def compare(self, values):
        a, b = [numbers(self.normalize(x)) for x in values]
        assert wire(a, b), (a, b)
        return a

    def state(self):
        return self.compare([s.state(self.extra) for s in self.sides])

    def check(self, path, body=None, *, auth=True, method='GET', status=200, mutate=False):
        print(method, path, status, flush=True)
        result = self.compare([s.http(path, body, auth, method) for s in self.sides])
        assert result[0] == status, result
        after = self.state()
        if not mutate:
            assert wire(self.last, after), (self.last, after)
        self.last = after
        self.count += 1
        return result[2]


@contextmanager
def paired(*, settings=False, seeded_jobs=0, seed='', extra='NULL', normalize=lambda x: x):
    if not __debug__:
        raise SystemExit('assertions required')
    parser = argparse.ArgumentParser()
    parser.add_argument('--parent-netns')
    for key in ('rust', 'c'):
        parser.add_argument('--'+key, type=Path, default=os.getenv('VIDEOROLL_'+key.upper()+'_TEST_BINARY'))
    args = parser.parse_args()
    if not all(b and b.is_file() and os.access(b, os.X_OK) for b in (args.rust, args.c)):
        parser.error('provide executable --rust and --c binaries')
    assert not args.rust.samefile(args.c)
    if not args.parent_netns:
        os.execvpe('unshare', ['unshare', '-mn', '--propagation', 'private', sys.executable, '-B', sys.argv[0],
                   '--parent-netns', os.readlink('/proc/self/ns/net'), '--rust', str(args.rust.resolve()),
                   '--c', str(args.c.resolve())], {'PATH': PATH})
    with tempfile.TemporaryDirectory(prefix='vr-pair-', dir='/run') as tmp, ExitStack() as stack:
        env = {'PATH': PATH, 'HOME': tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        stack.callback(f.close)
        f.init()
        if seed:
            f.sql(seed)
        pair = Pair([Side(f, stack, name, binary, settings, seeded_jobs) for name, binary in
                     [('rustdb', args.rust), ('cdb', args.c)]], extra, normalize)
        yield pair
    print(f'PASS {pair.count} pairs; queue counts unchanged, traced processes and PG18 cleaned up')
