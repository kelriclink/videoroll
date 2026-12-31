#!/usr/bin/env python3
"""Restart a disposable PG18 and verify the real C API refills without traffic."""

import argparse
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from urllib.parse import urlencode
from uuid import uuid4


IMAGE = "pgvector/pgvector:pg18"
HEALTH = {"status": "ok", "service": "videoroll-v2"}
DOWN = {"status": "unavailable", "database": "unavailable"}
EXPECTED_CONNECTIONS = 12


def docker(*args):
    return subprocess.check_output(["docker", *args], text=True, timeout=45).strip()


def request(port, path):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        conn.request("GET", path)
        response = conn.getresponse()
        return (response.status, json.loads(response.read()),
                response.getheader("x-videoroll-db-available"))
    finally:
        conn.close()


def wait_for(check, description, process=None, seconds=30):
    deadline = time.monotonic() + seconds
    last = None
    while time.monotonic() < deadline:
        if process is not None and process.poll() is not None:
            raise RuntimeError(f"API exited early with status {process.returncode}")
        try:
            last = check()
            if last:
                return last
        except (OSError, http.client.HTTPException, subprocess.CalledProcessError) as error:
            last = error
        time.sleep(0.15)
    raise AssertionError(f"timed out waiting for {description}; last result: {last!r}")


def run(binary, root, container):
    version = "SELECT current_setting('server_version_num')"
    sessions = ("SELECT count(*),coalesce(extract(epoch FROM max(backend_start)-min(backend_start)),0)"
                " FROM pg_stat_activity WHERE application_name='videoroll-c-backend'")

    def sql(statement):
        return docker("exec", container, "psql", "-h", "/var/run/postgresql", "-U", "postgres",
                      "-d", "vr_recovery", "-XAt", "-v", "ON_ERROR_STOP=1", "-c", statement)

    def pg_ready():
        # The image briefly serves a private init server before creating the DB.
        return subprocess.run(["docker", "exec", container, "sh", "-c",
                               'read -r comm </proc/1/comm && test "$comm" = postgres && '
                               'exec pg_isready -h /var/run/postgresql -d vr_recovery -U postgres'],
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=10).returncode == 0

    wait_for(pg_ready, "PG18 startup")
    assert 180000 <= int(sql(version)) < 190000
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    env = {"PATH": os.environ["PATH"], "HOME": str(root), "VIDEOROLL_V2_STORAGE_ROOT": str(root),
           "DATABASE_URL": "postgresql://postgres:fixture@/vr_recovery?" +
                           urlencode({"host": str(root / "pg"), "connect_timeout": 2}),
           "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}", "VIDEOROLL_V2_WORKERS": "1",
           "VIDEOROLL_V2_INTERNAL_TOKEN": "vr-recovery-fixture-token-not-for-production",
           "INTERNAL_API_SECRET": "vr-recovery-fixture-secret-not-for-production"}
    logfile = root / "api.log"
    with logfile.open("wb") as log:
        api = subprocess.Popen([str(binary), "api"], cwd=root, env=env, stdout=log, stderr=log)
        try:
            full = (200, HEALTH, str(EXPECTED_CONNECTIONS))
            wait_for(lambda: request(port, "/health") == full, "initial healthy pool", api)
            # The pool is healthy but this empty database has no business schema.
            assert request(port, "/ready")[:2] == (503, {"status": "unavailable"})
            pid = api.pid
            print(f"PASS PG18 before restart: API pid={pid}, /health=200, idle=12, /ready=503", flush=True)

            # Split restart so an explicit down-state assertion cannot race startup.
            docker("stop", "--time", "5", container)
            wait_for(lambda: request(port, "/health") == (503, DOWN, "0"), "unhealthy pool", api)
            print(f"PASS PG18 stopped: same API pid={pid}, /health=503, idle=0", flush=True)
            docker("start", container)
            wait_for(pg_ready, "PG18 restart", api)

            def refilled():
                count, spread = sql(sessions).split("|")
                return float(spread) if int(count) == EXPECTED_CONNECTIONS else None

            # Use a separate psql client, not the API, to prove autonomous refill.
            spread = wait_for(refilled, "all API connections to be recreated without HTTP traffic", api)
            assert spread >= 10, f"refill was not rate limited: {spread:.3f}s across 12 sessions"
            assert api.poll() is None and api.pid == pid
            assert request(port, "/health") == full
            assert request(port, "/ready")[:2] == (503, {"status": "unavailable"})
            print(f"PASS PG18 restarted: same API pid={pid}, /health=200, idle=12, /ready=503; "
                  f"12 fresh sessions established across {spread:.2f}s without HTTP traffic", flush=True)
        except BaseException:
            print(logfile.read_text(errors="replace"), flush=True)
            raise
        finally:
            if api.poll() is None:
                api.terminate()
                try:
                    api.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    api.kill()
                    api.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("c_binary", type=Path)
    binary = parser.parse_args().c_binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-pool-recovery-", dir="/tmp") as tmp:
        root = Path(tmp)
        pg_socket = root / "pg"
        pg_socket.mkdir()
        pg_socket.chmod(0o777)  # container's postgres UID owns the socket, temp parent is private
        container = docker("run", "-d", "--pull=never", "--network=none",
                           "--name", "vr-pool-recovery-" + uuid4().hex,
                           "--mount", f"type=bind,src={pg_socket},dst=/var/run/postgresql",
                           "-e", "POSTGRES_DB=vr_recovery", "-e", "POSTGRES_PASSWORD=fixture",
                           IMAGE, "-c", "listen_addresses=")
        try:
            run(binary, root, container)
        finally:
            docker("rm", "-f", "-v", container)


if __name__ == "__main__":
    main()
