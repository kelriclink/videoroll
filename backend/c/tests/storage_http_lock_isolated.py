#!/usr/bin/env python3
"""Reproduce HTTP loop starvation with a PostgreSQL lock in disposable PG18."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

# Reuse the C/Rust harness without starting Rust.
os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/bin/false")
import source_recovery_differential as fixture

STORAGE = "/api/v1/settings/storage"
PROGRESS = "/api/v1/maintenance/storage/cleanup-terminal"
OVERVIEW = "/api/v1/system/overview"


def hit(port, path, method="GET", timeout=15):
    req = Request(f"http://127.0.0.1:{port}{path}", method=method,
                  data=b'{"asset_ttl_days":24}' if method == "PUT" else None,
                  headers={"x-videoroll-v2-internal-token": fixture.TOKEN,
                           "content-type": "application/json"})
    started = time.monotonic()
    try:
        response = urlopen(req, timeout=timeout)
    except HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response), time.monotonic() - started


def verify_lock(port, method, baseline_timeout):
    fixture.sql("INSERT INTO app_settings(key,value_json) VALUES "
                "('storage.retention','{\"asset_ttl_days\":24}') ON CONFLICT DO NOTHING")
    lock = subprocess.Popen(["docker", "exec", "-i", fixture.CONTAINER, "psql", "-U", "postgres",
                             "-Atq", "-v", "ON_ERROR_STOP=1"], text=True,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        lock_sql = ("LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE" if method == "GET"
                    else "SELECT key FROM app_settings WHERE key='storage.retention' FOR UPDATE")
        lock.stdin.write(f"BEGIN;\n{lock_sql};\nSELECT 'locked';\n")
        lock.stdin.flush()
        for line in lock.stdout:
            if line.strip() == "locked":
                break
        else:
            raise AssertionError("failed to take test lock")
        with ThreadPoolExecutor(4) as executor:
            try:
                pending = executor.submit(hit, port, STORAGE + "?include_capabilities=true", method,
                                          (baseline_timeout or 6) + 10)
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    if fixture.sql("SELECT count(*) FROM pg_stat_activity WHERE pid<>pg_backend_pid() "
                                   "AND wait_event_type='Lock' AND query LIKE '%app_settings%'") != "0":
                        break
                    time.sleep(0.025)
                else:
                    raise AssertionError("storage handler did not wait on the injected lock")
                # A table lock also blocks the cleanup status query. Health is
                # DB-independent; the PUT row lock leaves other reads unaffected.
                other = {path: executor.submit(hit, port, path, "GET", baseline_timeout or 6)
                         for path in ("/health", PROGRESS)}
                if baseline_timeout:
                    for request in other.values():
                        try:
                            request.result()
                        except TimeoutError:
                            continue
                        raise AssertionError("expected the baseline HTTP loop to stall")
                    print(f"BASELINE {method}: both other requests timed out at {baseline_timeout}s", flush=True)
                else:
                    status, body, elapsed = other["/health"].result(timeout=2)
                    assert status == 200 and elapsed < 0.9, (status, body, elapsed)
                    print(f"FIXED {method}: /health HTTP 200 in {elapsed:.3f}s", flush=True)
                    status, body, elapsed = pending.result(timeout=6)
                    assert (status, body) == (503, {"detail": "storage settings temporarily unavailable"}), (status, body)
                    print(f"FIXED {method}: locked request returned {status} in {elapsed:.3f}s", flush=True)
                    status, body, elapsed = other[PROGRESS].result(timeout=6)
                    assert status == (500 if method == "GET" else 200), (status, body)
                    print(f"FIXED {method}: cleanup progress returned {status} in {elapsed:.3f}s", flush=True)
            finally:
                lock.stdin.write("ROLLBACK;\n\\q\n")
                lock.stdin.flush()
    finally:
        lock.stdin.close()
        lock.wait(timeout=10)
        lock.stdout.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", action="store_true", help="expect HTTP loop starvation")
    parser.add_argument("--baseline-timeout", type=int, default=2, help="probe timeout in seconds (default: 2)")
    options = parser.parse_args()
    if options.baseline_timeout < 1:
        parser.error("baseline timeout must be positive")
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-storage-http-") as tmp:
            instance = fixture.start(fixture.C.resolve(), Path(tmp), db)
            port = instance[2]
            try:
                for method in ("GET", "PUT"):
                    verify_lock(port, method, options.baseline_timeout if options.baseline else None)
                status, body, _ = hit(port, STORAGE, "PUT")
                assert (status, body) == (200, {"asset_ttl_days": 24}), (status, body)
                status, body, _ = hit(port, STORAGE + "?include_capabilities=true")
                assert status == 200 and body["asset_ttl_days"] == 24 and body["capabilities"], (status, body)
                jobs = (STORAGE + "?include_capabilities=true", PROGRESS, OVERVIEW) * 12
                with ThreadPoolExecutor(3) as executor:
                    measurements = list(executor.map(lambda path: hit(port, path), jobs))
                for path in dict.fromkeys(jobs):
                    timings = [(status, elapsed) for target, (status, _, elapsed) in zip(jobs, measurements)
                               if target == path]
                    assert all(status == 200 for status, _ in timings), (path, timings)
                    print(f"{path}: {len(timings)} HTTP 200, max {max(t for _, t in timings):.3f}s", flush=True)
            finally:
                fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
