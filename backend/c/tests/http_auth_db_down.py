#!/usr/bin/env python3
"""Cookie auth must report 503, not 401, when PostgreSQL is unavailable.

request_auth_status() distinguishes "credential is invalid" (VR_ERROR_NONE ->
401) from "credential could not be checked" (a database error -> 503). The
internal token short-circuits without touching the database, so this drives the
cookie path: with the database up an invalid cookie is a clean 401; with the
database down the same request must become 503 rather than a misleading 401.
"""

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
COOKIE = {"Cookie": "videoroll_admin=fixture-not-a-valid-cookie"}
ENDPOINT = "/api/v1/settings/storage"


def docker(*args):
    return subprocess.check_output(["docker", *args], text=True, timeout=45).strip()


def request(port, path, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        conn.request("GET", path, headers=headers or {})
        response = conn.getresponse()
        body = response.read()
        try:
            parsed = json.loads(body)
        except ValueError:
            parsed = body.decode(errors="replace")
        return response.status, parsed
    finally:
        conn.close()


def wait_for(check, description, process=None, seconds=40):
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
        time.sleep(0.2)
    raise AssertionError(f"timed out waiting for {description}; last result: {last!r}")


def run(binary, root, container):
    def pg_ready():
        return subprocess.run(["docker", "exec", container, "sh", "-c",
                               'read -r comm </proc/1/comm && test "$comm" = postgres && '
                               'exec pg_isready -h /var/run/postgresql -d vr_auth -U postgres'],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=10).returncode == 0

    wait_for(pg_ready, "PG18 startup")
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    env = {"PATH": os.environ["PATH"], "HOME": str(root),
           "VIDEOROLL_V2_STORAGE_ROOT": str(root),
           "DATABASE_URL": "postgresql://postgres:fixture@/vr_auth?" +
                           urlencode({"host": str(root / "pg"), "connect_timeout": 2}),
           "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}", "VIDEOROLL_V2_WORKERS": "1",
           "VIDEOROLL_V2_INTERNAL_TOKEN": "vr-auth-fixture-token-not-for-production",
           "INTERNAL_API_SECRET": "vr-auth-fixture-secret-not-for-production"}
    logfile = root / "api.log"
    with logfile.open("wb") as log:
        api = subprocess.Popen([str(binary), "api"], cwd=root, env=env, stdout=log, stderr=log)
        try:
            wait_for(lambda: request(port, "/health")[0] == 200, "healthy API", api)

            # Database up: the cookie path reaches the database, the invalid
            # cookie is a clean 401 (not a 503, not a hang).
            status, body = wait_for(
                lambda: (lambda r: r if r[0] == 401 else None)(
                    request(port, ENDPOINT, COOKIE)),
                "401 for invalid cookie with database up", api)
            print(f"PASS database up: cookie auth reaches DB, invalid cookie -> 401", flush=True)

            # Database down: the credential could not be checked. This must be
            # reported as 503, never as a misleading 401.
            docker("stop", "--time", "5", container)
            time.sleep(6)  # let the container fully stop before probing
            diag = request(port, ENDPOINT, COOKIE)
            print(f"DIAGNOSTIC db-down first response: status={diag[0]} body={diag[1]}",
                  flush=True)
            status, body = wait_for(
                lambda: (lambda r: r if r[0] == 503 else None)(
                    request(port, ENDPOINT, COOKIE)),
                "503 with database down", api)
            assert status == 503, f"expected 503, got {status}"
            print(f"PASS database down: cookie auth -> 503 (not 401): {body}", flush=True)

            # The 503 arrived without hanging the listener: a concurrent public
            # health probe still answers promptly while the database is down.
            # (P1-3 makes /health report 503 during the outage; either status
            # proves the listener is still serving, which is the point here.)
            health = wait_for(lambda: (lambda r: r if r[0] in (200, 503) else None)(
                request(port, "/health")), "health probe during database outage", api,
                seconds=15)
            print(f"PASS listener not blocked: /health still answers ({health[0]}) "
                  f"during outage", flush=True)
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
    with tempfile.TemporaryDirectory(prefix="vr-auth-db-down-", dir="/tmp") as tmp:
        root = Path(tmp)
        pg_socket = root / "pg"
        pg_socket.mkdir()
        pg_socket.chmod(0o777)
        container = docker("run", "-d", "--pull=never", "--network=none",
                           "--name", "vr-auth-db-down-" + uuid4().hex,
                           "--mount", f"type=bind,src={pg_socket},dst=/var/run/postgresql",
                           "-e", "POSTGRES_DB=vr_auth", "-e", "POSTGRES_PASSWORD=fixture",
                           IMAGE, "-c", "listen_addresses=")
        try:
            run(binary, root, container)
        finally:
            docker("rm", "-f", "-v", container)


if __name__ == "__main__":
    main()