#!/usr/bin/env python3
"""Deterministic stress / cancellation for the off-loop C workdir scanner.

The actual C binary runs only with a disposable PG18/full schema and workdir.
A test-only preload slows readdir on synthetic slow-* entries and announces
the start via a private marker, so concurrent /health is tested while scans
are provably running, rather than relying on machine disk/cache speed. No
production hooks or environment are changed.
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import source_recovery_differential as f
from http_read_contract_differential import AUTH


SOURCE = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct dirent *readdir(DIR *dir) {
    /* dlsym per invocation avoids shared lazy initialization in two workers. */
    struct dirent *(*real_readdir)(DIR *) = dlsym(RTLD_NEXT, "readdir");
    struct dirent *entry = real_readdir(dir);
    if (entry && strncmp(entry->d_name, "slow-", 5) == 0) {
        static _Thread_local int announced;
        if (!announced) {
            const char *marker = getenv("VR_TEST_SCAN_MARKER");
            int fd = marker ? open(marker, O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC, 0600) : -1;
            if (fd >= 0) {
                (void)write(fd, "x", 1);
                close(fd);
            }
            announced = 1;
        }
        const struct timespec pause = { .tv_nsec = 10000000L };
        nanosleep(&pause, NULL);
    }
    return entry;
}
"""
URL = "/api/v1/maintenance/workdir"


def get(port, path=URL, auth=AUTH, timeout=25):
    try:
        response = urlopen(Request(f"http://127.0.0.1:{port}" + path, headers=auth),
                           timeout=timeout)
    except HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response)


def wait_marker(marker, expected, timeout=5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if marker.exists() and marker.stat().st_size >= expected:
            return
        time.sleep(.01)
    raise AssertionError(f"only {marker.stat().st_size if marker.exists() else 0} scanners announced; expected {expected}")


def abandoned_request(port):
    peer = socket.create_connection(("127.0.0.1", port), timeout=2)
    request = (f"GET {URL} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
               f"x-videoroll-v2-internal-token: {f.TOKEN}\r\n"
               "Connection: close\r\n\r\n")
    peer.sendall(request.encode("ascii"))
    return peer


def retry_busy(port):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        outcome = get(port)
        if outcome[0] != 503:
            return outcome
        time.sleep(.02)
    raise AssertionError("worker slot never recovered")


def main():
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-workdir-async-") as directory:
            temp = Path(directory)
            work = temp / "work"
            marker = temp / "start-count"
            lib = temp / "delay.so"
            (temp / "delay.c").write_text(SOURCE)
            subprocess.run(["cc", "-shared", "-fPIC", "-o", str(lib),
                            str(temp / "delay.c"), "-ldl"], check=True)
            old = f.env_for
            f.env_for = lambda root, database: dict(
                old(root, database), VIDEOROLL_V2_WORK_DIR=str(work),
                WORKDIR_RECENT_GRACE_SECONDS="0", LD_PRELOAD=str(lib),
                VR_TEST_SCAN_MARKER=str(marker))
            instance = None
            peer = None
            try:
                instance = f.start(f.C, temp, db)
                port = instance[2]
                owner = work / "youtube" / "stress"
                owner.mkdir(parents=True)
                payload = owner / "payload"
                payload.write_bytes(b"x")
                for n in range(20000):
                    os.link(payload, owner / f"bulk-{n}")
                for n in range(150):
                    os.link(payload, owner / f"slow-{n}")
                assert get(port, auth={})[0] == 401
                assert not marker.exists(), "unauthorized request started scan"

                with ThreadPoolExecutor(max_workers=3) as pool:
                    scans = [pool.submit(get, port) for _ in range(2)]
                    wait_marker(marker, 2)
                    started = time.monotonic()
                    assert get(port, "/health", auth={}, timeout=1)[0] == 200
                    health_seconds = time.monotonic() - started
                    assert health_seconds < .5 and all(not x.done() for x in scans), health_seconds
                    assert get(port) == (503, {"detail": "workdir scanner busy"})
                    for scan in scans:
                        status, body = scan.result(timeout=10)
                        assert status == 200 and body["total_bytes"] == 20151
                    print(f"PASS concurrent health ({health_seconds:.3f}s) during 2 large scans, third overload bounded", flush=True)

                    # Prove that a dropped connection cancels and recycles the
                    # slot while a separate scan is still active.
                    active = pool.submit(retry_busy, port)
                    peer = abandoned_request(port)
                    wait_marker(marker, 4)
                    peer.close(); peer = None
                    replacement = pool.submit(retry_busy, port)
                    wait_marker(marker, 5, timeout=1)
                    assert not active.done(), "slot did not recycle until other scan ended"
                    assert replacement.result(timeout=10)[0] == 200
                    assert active.result(timeout=10)[0] == 200
                    print("PASS disconnected scan cancels and slot is reusable", flush=True)

                shutil.rmtree(owner)
                owner.mkdir()
                deep = owner
                for _ in range(130):
                    deep = deep / "d"
                    deep.mkdir()
                assert retry_busy(port) == (500, {"detail": "internal server error"})
                assert deep.is_dir()
                print("PASS bounded recursion fails closed without deletion", flush=True)

                # Force scan deadline at 15 seconds; no partial report is
                # returned and the event loop remains responsive during it.
                shutil.rmtree(owner)
                owner.mkdir()
                for n in range(1600):
                    (owner / f"slow-{n}").touch()
                with ThreadPoolExecutor(max_workers=1) as pool:
                    before = marker.stat().st_size
                    started = time.monotonic()
                    future = pool.submit(retry_busy, port)
                    wait_marker(marker, before + 1)
                    assert get(port, "/health", auth={}, timeout=1)[0] == 200
                    assert future.result(timeout=20) == (500, {"detail": "internal server error"})
                    elapsed = time.monotonic() - started
                    assert 13 < elapsed < 20, elapsed
                    assert len(list(owner.iterdir())) == 1600
                print(f"PASS elapsed scan deadline ({elapsed:.2f}s), no partial results or deletion", flush=True)

                # Shutdown while a timed scan is running: the worker cannot
                # outlive server/database ownership or dereference closed wsi.
                before = marker.stat().st_size
                peer = abandoned_request(port)
                wait_marker(marker, before + 1)
                process, _, _ = instance
                process.terminate()
                assert process.wait(timeout=5) == 0
                print("PASS server shutdown cancels and joins in-flight scanner", flush=True)
            finally:
                if peer is not None:
                    peer.close()
                if instance is not None:
                    f.stop(instance)
                f.env_for = old
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
