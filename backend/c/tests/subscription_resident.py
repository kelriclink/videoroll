import concurrent.futures
import http.server
import pathlib
import secrets
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

NAME = "vr-subscription-resident-" + secrets.token_hex(8)
IMAGE = "pgvector/pgvector:pg18"
RSS = b'''<feed xmlns="http://www.w3.org/2005/Atom" xmlns:yt="http://www.youtube.com/xml/schemas/2015">
<entry><yt:videoId>fixture0001</yt:videoId><published>2025-01-02T00:00:00Z</published></entry>
<entry><yt:videoId>fixture0001</yt:videoId><published>2025-01-03T00:00:00Z</published></entry>
</feed>'''
FLAT = b'{"id":"fixture0001","timestamp":1735776000}\n{"id":"fixture0001"}\n'

class Mock(http.server.BaseHTTPRequestHandler):
    mode = "failure"
    arrived = threading.Event()
    release = threading.Event()

    def do_GET(self):
        if self.mode == "race" and self.path == "/primary":
            self.arrived.set()
            if not self.release.wait(4):
                self.send_error(504)
                return
        body = None
        if self.mode == "race" and self.path == "/rss":
            body = RSS
        if self.mode == "flat" and self.path in ("/primary", "/shorts"):
            body = FLAT
        if body is None:
            self.send_response(503)
            body = b""
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass

def cmd(*args, **kwargs):
    return subprocess.run(args, check=True, text=True, timeout=20, **kwargs)

def psql(sql):
    return cmd("docker", "exec", "-i", NAME, "psql", "-XAtq", "-v", "ON_ERROR_STOP=1", "-U", "postgres",
               "-d", "postgres", input=sql, stdout=subprocess.PIPE).stdout.strip()

def main():
    with tempfile.TemporaryDirectory(prefix="vr-subscription-pg-", dir="/tmp") as directory:
        # No existing volume, no published port, no TCP listeners, no image pull.
        pathlib.Path(directory).chmod(0o777)
        cmd("docker", "run", "--pull=never", "--rm", "--detach", "--name", NAME, "--network=none",
            "-e", "POSTGRES_HOST_AUTH_METHOD=trust", "-v", directory + ":/fixture-socket", IMAGE,
            "-c", "listen_addresses=", "-c", "unix_socket_directories=/var/run/postgresql,/fixture-socket",
            stdout=subprocess.DEVNULL)
        try:
            for _ in range(100):
                ready = subprocess.run(["docker", "exec", NAME, "test", "-S", "/fixture-socket/.s.PGSQL.5432"],
                                       timeout=2, check=False).returncode == 0
                if ready and pathlib.Path(directory, ".s.PGSQL.5432").exists():
                    # Docker entrypoint initial server also creates the socket; wait for final server.
                    status = cmd("docker", "exec", NAME, "ps", "-o", "comm=", "-p", "1", stdout=subprocess.PIPE)
                    if status.stdout.strip() == "postgres":
                        break
                time.sleep(0.1)
            else:
                raise AssertionError("fixture postgres not ready")
            path = pathlib.Path("../../backend/c/tests/bootstrap_legacy_for_integration.sql")
            psql(path.read_text())
            psql("""
                ALTER TABLE tasks ADD COLUMN runtime_owner text, ADD COLUMN runtime_origin text;
                CREATE TABLE vr2_workflows (id uuid PRIMARY KEY, task_id uuid REFERENCES tasks(id),
                    generation integer, state text, current_stage text, configuration jsonb);
                CREATE TABLE workflow_events (id uuid PRIMARY KEY, workflow_id uuid REFERENCES vr2_workflows(id),
                    job_id uuid, kind text, details jsonb);
                ALTER TABLE operation_inbox ADD COLUMN workflow_id uuid REFERENCES vr2_workflows(id),
                    ADD COLUMN task_id uuid REFERENCES tasks(id), ADD COLUMN stage text,
                    ADD COLUMN generation integer, ADD COLUMN max_attempts integer, ADD COLUMN runtime_engine text;
            """)
            psql("INSERT INTO youtube_sources(id,source_type,source_id,scan_interval_minutes,auto_process) VALUES "
                 "('00000000-0000-4000-8000-000000000001','channel','fixturechannelA',0,true),"
                 "('00000000-0000-4000-8000-000000000002','channel','fixturechannelB',0,false);")
            with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Mock) as server:
                thread = threading.Thread(target=server.serve_forever, daemon=True)
                thread.start()
                uri = "postgresql://postgres@/postgres?host=" + urllib.parse.quote(directory, safe="")
                def run(*args):
                    text = cmd(sys.argv[1], uri, str(server.server_port), *args, stdout=subprocess.PIPE).stdout
                    return tuple(map(int, text.split()))
                try:
                    assert run("hold-lock") == (1, 1, 0, 0, 0, 0, 0)
                    assert run() == (1, 0, 0, 0, 1, 0, 3)
                    assert psql("SELECT total_failed_scan_count FROM youtube_sources WHERE source_id='fixturechannelA';") == "1"
                    assert run() == (1, 0, 1, 0, 0, 0, 0)  # fresh process; no fetch
                    psql("UPDATE youtube_sources SET last_scan_finished_at=now()-interval '61 seconds' "
                         "WHERE source_id='fixturechannelA';")
                    Mock.mode = "race"
                    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
                        first = executor.submit(run)
                        try:
                            assert Mock.arrived.wait(3), "first consumer never reached provider"
                            assert run() == (0, 0, 0, 0, 0, 0, 0), "second consumer reached leased source"
                        finally:
                            Mock.release.set()
                        assert first.result() == (1, 0, 0, 1, 0, 0, 3)
                    assert psql("SELECT count(*) FROM tasks;") == "1"
                    assert psql("SELECT count(*) FROM operation_inbox WHERE stage='download';") == "1"
                    Mock.mode = "flat"
                    assert run() == (1, 0, 0, 1, 0, 0, 2)
                    assert psql("SELECT count(*) FROM tasks;") == "1"
                    assert psql("SELECT count(*) FROM operation_inbox;") == "1"
                    assert psql("SELECT count(*) FROM ingested_videos WHERE source_id='fixture0001';") == "1"
                    assert psql("SELECT last_scan_skipped_duplicates FROM youtube_sources "
                                "WHERE source_id='fixturechannelA';") == "1"
                    assert psql("SELECT last_scan_started_at IS NULL FROM youtube_sources "
                                "WHERE source_id='fixturechannelB';") == "t"
                    psql("INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{\"paused\":true}');")
                    assert run() == (0, 0, 0, 0, 0, 1, 0)
                finally:
                    server.shutdown()
                    thread.join()
        finally:
            cmd("docker", "stop", "-t", "2", NAME, stdout=subprocess.DEVNULL)
    print("PASS subscription_resident: persisted cooldown, lock/lease exclusion, RSS/flat, download queue dedupe, explicit source, pause")

if __name__ == "__main__":
    main()
