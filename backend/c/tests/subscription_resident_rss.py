import contextlib
import os
from pathlib import Path
import select
import signal
import socket
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time

from knowledge_canonical_get_differential import Fixture, namespace_check
from subscription_rss_provider import ATOM, CANONICAL, LocalProxy, header

SOURCE = "00000000-0000-4000-8000-000000000001"
OTHER = "00000000-0000-4000-8000-000000000002"
REPLACEMENT = "00000000-0000-4000-8000-000000000003"
SCOPE = f" WHERE id='{SOURCE}'"
SUCCESS = (1, 1, 0, 0, 0, 1, 0, 0, 2)
FAILED = (1, 1, 0, 0, 0, 0, 1, 0, 2)
COOLING = (1, 1, 0, 1, 0, 0, 0, 0, 0)
IDLE = (1, 0, 0, 0, 0, 0, 0, 0, 0)
PAUSED = (1, 0, 0, 0, 0, 0, 0, 1, 0)
HELD = (0, 1, 0, 0, 0, 0, 0, 0, 2)
BLOCKED = (0, 1, 0, 0, 0, 0, 0, 0, 0)
PAUSE_HELD = (0, 1, 0, 0, 0, 0, 0, 1, 2)
FRESH_ATOM = ATOM.replace(b'fixture0001', b'fixture0002')
FRESH_ENTRY = FRESH_ATOM.splitlines()[1]
MIXED_ATOM = ATOM.replace(b'</feed>', FRESH_ENTRY + b'\n' +
                          FRESH_ENTRY.replace(b'fixture0002', b'notfixture1') + b'\n</feed>')


class Origin(socketserver.BaseRequestHandler):
    def handle(self):
        proxy = self.server
        mode = proxy.mode
        self.request.settimeout(4)
        tunnel = header(self.request)
        assert tunnel.splitlines()[0] == b'CONNECT www.youtube.com:443 HTTP/1.1', tunnel
        assert b'proxy-authorization:' not in tunnel.lower()
        proxy.modes.append(mode)
        if mode == 'proxy-error':
            self.request.sendall(b'HTTP/1.1 502 Failed\r\nContent-Length: 0\r\n\r\n')
            return
        self.request.sendall(b'HTTP/1.1 200 Connection Established\r\n\r\n')
        with proxy.context.wrap_socket(self.request, server_side=True) as stream:
            req = header(stream)
            assert req.splitlines()[0] == f'GET {CANONICAL} HTTP/1.1'.encode(), req
            assert b'cookie:' not in req.lower() and b'authorization:' not in req.lower()
            proxy.origins.append(mode)
            if mode == 'origin-error':
                stream.sendall(b'HTTP/1.1 503 Failed\r\nContent-Length: 0\r\n\r\n')
                return
            body = {'foreign-id': MIXED_ATOM,
                    'empty': ATOM.split(b'<entry>', 1)[0] + b'</feed>'}.get(mode, ATOM)
            if mode in {'stolen', 'expired', 'pause', 'cancel'}:
                body = FRESH_ATOM
            response = f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode()
            if mode == 'cancel':
                # Deliver a complete fresh entry, but not the complete response.
                stream.sendall(response + body.split(b'</entry>', 1)[0] + b'</entry>')
            if mode in {'race', 'stolen', 'expired', 'pause', 'cancel'}:
                proxy.arrived.set()
                assert proxy.release.wait(10), mode
                if mode == 'cancel':
                    return
            stream.sendall(response + body)


@contextlib.contextmanager
def worker(directory, db, port):
    p = subprocess.Popen([str(directory / 'check'), db, str(port)], env={'PATH': '/usr/bin:/bin'},
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        yield p
        p.stdin.close()
        assert p.wait(12) == 0, p.stderr.read().decode()
    finally:
        if p.poll() is None:
            p.kill()
            p.wait(5)
        for f in (p.stdin, p.stdout, p.stderr):
            f.close()


def trigger(p):
    p.stdin.write(b'r')
    p.stdin.flush()


def result(p):
    assert select.select([p.stdout], [], [], 12)[0], 'round deadline'
    line = p.stdout.readline()
    assert line, p.poll()
    return tuple(map(int, line.split()))


def verify(f, directory, proxy):
    f.sql(f'''INSERT INTO youtube_sources(id,source_type,source_id,scan_interval_minutes,auto_process,license)
         VALUES ('{SOURCE}','channel','fixturechannelA',0,true,'own'),
                ('{OTHER}','channel','fixturechannelOther',0,true,'own')''')
    other = f.sql(f"SELECT to_jsonb(s) FROM youtube_sources s WHERE id='{OTHER}'")
    port = proxy.server_address[1]

    def settings(value):
        f.sql(f"""INSERT INTO app_settings(key,value_json) VALUES ('youtube.settings','{value}')
                   ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")

    def pause(on):
        f.sql(f"""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{{"paused":{str(on).lower()}}}')
                   ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")

    def counts():
        return f.sql('SELECT total_scan_count,total_failed_scan_count,last_scan_created_count,'
                     'last_scan_skipped_duplicates,last_scan_started_pipeline_count,scan_lock_owner IS NULL'
                     ' FROM youtube_sources' + SCOPE)

    def durable():
        return f.sql('SELECT jsonb_build_array((SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'
                     '(SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM ingested_videos i),'
                     '(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),'
                     '(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w))')

    def finish_fields():
        return f.sql("SELECT (to_jsonb(s) - ARRAY['last_scan_started_at','updated_at','scan_lock_until',"
                     "'scan_lock_owner','last_scan_error']) FROM youtube_sources s" + SCOPE)

    def expire():
        f.sql("UPDATE youtube_sources SET scan_lock_until=clock_timestamp()-interval '1 second'" + SCOPE)

    def one(mode, expected, contacted):
        proxy.mode = mode
        seen = len(proxy.modes)
        with worker(directory, f.db, port) as p:
            trigger(p)
            assert (got := result(p)) == expected, (mode, got, expected)
        assert proxy.modes[seen:] == ([mode] if contacted else []), proxy.modes

    good = '{"cookies_enabled":false}'  # config fallback until a DB value is supplied
    settings(good)
    pause(True)
    one('initial-pause', PAUSED, False)
    pause(False)
    one('success', SUCCESS, True)
    assert counts() == '1|0|1|0|1|t', counts()
    assert f.sql("SELECT source_id,published_at::date FROM ingested_videos") == 'fixture0001|2025-01-02'
    assert f.sql("SELECT stage,generation,max_attempts,runtime_engine FROM operation_inbox") == 'download|1|4|rust-v2'
    initial = durable()

    # Same process sees a DB edit of the proxy; settings cannot authorize a new port.
    proxy.mode = 'same-process'
    with worker(directory, f.db, port) as p:
        trigger(p)
        assert result(p) == SUCCESS
        assert counts() == '2|0|0|1|0|t'
        before, seen = finish_fields(), len(proxy.modes)
        wrong_port = 1 if port != 1 else 2
        settings(f'{{"cookies_enabled":false,"proxy":"http://127.0.0.1:{wrong_port}"}}')
        trigger(p)
        assert result(p) == HELD
        assert len(proxy.modes) == seen and finish_fields() == before and durable() == initial
    assert counts() == '2|0|0|1|0|f'
    assert f.sql("SELECT scan_lock_until BETWEEN now() AND now()+interval '60 seconds' FROM youtube_sources" + SCOPE) == 't'
    settings(f'{{"cookies_enabled":false,"proxy":"http://127.0.0.1:{port}"}}')
    one('restart-lease', IDLE, False)
    expire()
    one('origin-error', FAILED, True)
    assert counts() == '2|1|0|1|0|t' and durable() == initial
    assert f.sql('SELECT last_scan_error FROM youtube_sources' + SCOPE) == 'all YouTube feed fetch attempts failed'
    one('restart-cooldown', COOLING, False)
    f.sql("UPDATE youtube_sources SET last_scan_finished_at=now()-interval '61 seconds'" + SCOPE)
    one('empty', SUCCESS, True)
    assert counts() == '3|1|0|0|0|t' and durable() == initial
    assert f.sql('SELECT last_scan_discovered_count,last_nonempty_discovered_count FROM youtube_sources' + SCOPE) == '0|1'

    # Held transport/foreign item and a non-synthetic source must not settle.
    for mode in ('proxy-error', 'foreign-id', 'foreign-source'):
        if mode == 'foreign-source':
            f.sql("UPDATE youtube_sources SET source_id='channelOther'" + SCOPE)
        before = finish_fields()
        one(mode, BLOCKED if mode == 'foreign-source' else HELD, mode != 'foreign-source')
        assert finish_fields() == before and durable() == initial, mode
        expire()
    f.sql("UPDATE youtube_sources SET source_id='fixturechannelA'" + SCOPE)

    for mode, expected in [('race', SUCCESS), ('stolen', HELD), ('expired', HELD),
                           ('pause', PAUSE_HELD), ('cancel', HELD)]:
        proxy.mode = mode
        proxy.arrived.clear()
        proxy.release.clear()
        before, seen = finish_fields(), len(proxy.modes)
        with worker(directory, f.db, port) as p:
            trigger(p)
            try:
                assert proxy.arrived.wait(6), mode
                assert f.sql('SELECT scan_lock_until>now() FROM youtube_sources' + SCOPE) == 't'
                if mode == 'race':
                    # Second process doesn't pass due list while the first owns the lease.
                    with worker(directory, f.db, port) as contender:
                        trigger(contender)
                        assert result(contender) == IDLE
                elif mode == 'stolen':
                    f.sql(f"UPDATE youtube_sources SET scan_lock_owner='{REPLACEMENT}'" + SCOPE)
                elif mode == 'expired':
                    expire()
                elif mode == 'pause':
                    pause(True)
                elif mode == 'cancel':
                    start = time.monotonic()
                    p.send_signal(signal.SIGTERM)
                    assert result(p) == HELD and time.monotonic() - start < 4
            finally:
                proxy.release.set()
            if mode != 'cancel':
                assert (got := result(p)) == expected, (mode, got, expected)
        assert proxy.modes[seen:] == [mode], proxy.modes
        assert durable() == initial
        if mode != 'race':
            assert finish_fields() == before, mode
            if mode == 'stolen':
                assert f.sql('SELECT scan_lock_owner FROM youtube_sources' + SCOPE) == REPLACEMENT
            if mode == 'pause':
                one('paused-restart', PAUSED, False)
                pause(False)
            expire()
    one('after-expiry', SUCCESS, True)
    assert durable() == initial and counts() == '5|1|0|1|0|t', counts()
    assert f.sql('SELECT source_id FROM ingested_videos') == 'fixture0001'
    assert f.sql(f"SELECT to_jsonb(s) FROM youtube_sources s WHERE id='{OTHER}'") == other
    assert proxy.origins == [mode for mode in proxy.modes if mode != 'proxy-error'], proxy.origins
    print(f'PASS subscription resident RSS: {len(proxy.modes)} CONNECT, {len(proxy.origins)} TLS GET; persisted dedupe, reload, cooldown, held, restart, lease, pause and SIGTERM')


def main():
    directory, parent_net, parent_mnt = sys.argv[1:]
    directory = Path(directory)
    assert os.readlink('/proc/self/ns/mnt') != parent_mnt
    env = {'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'}
    namespace_check(env, parent_net)
    assert socket.if_nameindex() == [(1, 'lo')]
    with tempfile.TemporaryDirectory(prefix='vr-resident-rss-db-', dir='/tmp') as root:
        fixture = Fixture(Path(root), env)
        try:
            fixture.init()
            with LocalProxy(('127.0.0.1', 0), Origin) as proxy:
                proxy.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                proxy.context.load_cert_chain(directory / 'trusted.crt', directory / 'trusted.key')
                proxy.modes, proxy.origins, proxy.errors = [], [], []
                proxy.arrived, proxy.release = threading.Event(), threading.Event()
                thread = threading.Thread(target=proxy.serve_forever)
                thread.start()
                try:
                    verify(fixture, directory, proxy)
                    assert not proxy.errors, proxy.errors
                finally:
                    proxy.release.set()
                    proxy.shutdown()
                    thread.join()
        finally:
            fixture.close()


if __name__ == '__main__':
    main()
