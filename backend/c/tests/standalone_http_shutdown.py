#!/usr/bin/env python3
"""Exercise C standalone HTTP startup and SIGTERM teardown on disposable PG18.

Run: python3 backend/c/tests/standalone_http_shutdown.py /path/to/videoroll-c
Requires Docker access and a local pgvector/pgvector:pg18 image. Does not use
an inherited DATABASE_URL, production configuration, or a Rust binary.
"""

import argparse
from contextlib import contextmanager
from http.client import HTTPConnection, HTTPException
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
import time


ROLES = {
    "subtitle-service": "VIDEOROLL_V2_BIND",
    "youtube-ingest": "VIDEOROLL_V2_BIND",
    "egress-gateway": "VIDEOROLL_V2_EGRESS_BIND",
    "social-publisher": "VIDEOROLL_V2_SAU_BIND",
    "bilibili-publisher": "VIDEOROLL_V2_BIND",
}


@contextmanager
def postgres():
    name = "vr-standalone-shutdown-" + secrets.token_hex(8)
    password = secrets.token_hex(16)
    subprocess.run([
        "docker", "run", "-d", "--pull=never", "--name", name,
        "-p", "127.0.0.1::5432", "-e", f"POSTGRES_PASSWORD={password}",
        "pgvector/pgvector:pg18",
    ], check=True, stdout=subprocess.DEVNULL, timeout=30)
    try:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            ready = subprocess.run([
                "docker", "exec", name, "pg_isready", "-h", "127.0.0.1", "-U", "postgres",
            ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
            if ready.returncode == 0:
                break
            time.sleep(0.25)
        else:
            raise RuntimeError("disposable PostgreSQL did not start")
        version = subprocess.check_output([
            "docker", "exec", name, "psql", "-U", "postgres", "-Atqc", "SHOW server_version_num",
        ], text=True, timeout=5).strip()
        if int(version) // 10000 != 18:
            raise RuntimeError(f"expected PostgreSQL 18, got {version}")
        bind = subprocess.check_output([
            "docker", "port", name, "5432/tcp",
        ], text=True, timeout=5).strip()
        port = bind.removeprefix("127.0.0.1:")
        if not port.isdecimal():
            raise RuntimeError(f"expected exactly one loopback PostgreSQL port, got {bind!r}")
        # Startup opens a pool; /health and teardown need no application tables.
        yield f"postgresql://postgres:{password}@127.0.0.1:{port}/postgres"
    finally:
        subprocess.run(["docker", "rm", "-f", "-v", name], check=True,
                       stdout=subprocess.DEVNULL, timeout=20)


def wait_for_health(process, role, port):
    expected = {"status": "ok"}
    if role == "social-publisher":
        expected["driver"] = "sau"
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        connection = HTTPConnection("127.0.0.1", port, timeout=1)
        try:
            connection.request("GET", "/health")
            response = connection.getresponse()
            body = response.read()
            if response.status == 200 and json.loads(body) == expected:
                return
            raise RuntimeError(f"unexpected /health response (HTTP {response.status}, {body!r})")
        except (OSError, HTTPException):
            time.sleep(0.05)
        finally:
            connection.close()
    raise RuntimeError(f"did not become healthy (exit={process.poll()})")


def exercise(binary, role, bind_var, root, db):
    home = root / role
    home.mkdir()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    env = {
        "PATH": os.environ["PATH"],
        "HOME": str(home),
        "INTERNAL_API_SECRET": secrets.token_hex(32),
        bind_var: f"127.0.0.1:{port}",
    }
    # Explicitly omit DATABASE_URL for the database-free egress role.
    if role != "egress-gateway":
        env.update(DATABASE_URL=db, VIDEOROLL_V2_STORAGE_ROOT=str(home),
                   VIDEOROLL_V2_INTERNAL_TOKEN=secrets.token_hex(32))
    for key in ("ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS"):
        if key in os.environ:
            env[key] = os.environ[key]

    logfile = home / "service.log"
    with logfile.open("wb") as log:
        process = subprocess.Popen([binary, "service", role], env=env,
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            wait_for_health(process, role, port)
            process.terminate()  # SIGTERM, not SIGKILL or a second interrupt.
            status = process.wait(timeout=10)
            output = logfile.read_text(errors="replace")
            if status != 0:
                raise RuntimeError(f"expected normal exit (0) after SIGTERM, got {status}")
            if any(marker in output for marker in (
                "AddressSanitizer", "LeakSanitizer", "UndefinedBehaviorSanitizer", "runtime error:",
            )):
                raise RuntimeError("sanitizer diagnostic")
        except Exception as error:
            raise RuntimeError(f"{role}: {error}\n{logfile.read_text(errors='replace')}") from error
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    print(f"PASS {role}: GET /health 200, SIGTERM, exit 0", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, help="C backend executable")
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-standalone-shutdown-") as directory, postgres() as db:
        for role, bind_var in ROLES.items():
            exercise(binary, role, bind_var, Path(directory), db)


if __name__ == "__main__":
    main()
