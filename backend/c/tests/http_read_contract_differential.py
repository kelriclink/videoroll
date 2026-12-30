#!/usr/bin/env python3
"""Independent HTTP read/auth/wire-contract parity for C versus original Rust.

Run with VIDEOROLL_RUST_TEST_BINARY and VIDEOROLL_C_TEST_BINARY pointing to
matching builds. The recovery fixture starts PG18 on a random loopback port,
loads the actual full schema, and starts two isolated APIs. No production
credentials, remote services or writes via HTTP are used.

All scenarios in this file require exact matching status, response bodies and
(where relevant) media headers. Previously known mismatches are now fixed;
regressions to their old response bodies fail by default.
This is not a full qualification of any route: valid worker credentials,
real media processing and worker write transactions are not covered here.
"""
from dataclasses import dataclass
import hashlib
from http.client import HTTPConnection
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import source_recovery_differential as fixture


MISSING = "00000000-0000-0000-0000-000000000099"
AUTH = {"x-videoroll-v2-internal-token": fixture.TOKEN}


@dataclass(frozen=True)
class Response:
    status: int
    content_type: str
    body: object
    media_headers: tuple


def request(port, path, headers=None, measure_media=False):
    try:
        response = urlopen(
            Request(f"http://127.0.0.1:{port}" + path, headers=headers or {}),
            timeout=10,
        )
    except HTTPError as error:
        response = error
    with response:
        content_type = response.headers.get("Content-Type")
        raw = response.read()
        body = json.loads(raw) if content_type == "application/json" else raw
        media_headers = (
            tuple(response.headers.get(name) for name in (
                "Content-Length", "Content-Range", "Accept-Ranges",
                "Content-Disposition",
            )) if measure_media else ()
        )
        return Response(response.status, content_type, body, media_headers)


def compare(ports, path, headers=None, measure_media=False):
    return tuple(request(port, path, headers, measure_media) for port in ports)


def exact(ports, path, expected, headers=None, measure_media=False):
    rust, c = compare(ports, path, headers, measure_media)
    assert rust == c == expected, (path, rust, c, expected)


def json_response(status, obj):
    return Response(status, "application/json", obj, ())


def probes(ports):
    def wire(port, method, path):
        conn = HTTPConnection("127.0.0.1", port, timeout=10)
        try:
            conn.request(method, path)
            response = conn.getresponse()
            return (response.status, response.getheader("Allow"),
                    response.getheader("Content-Type"),
                    response.getheader("Content-Length"), response.read())
        finally:
            conn.close()

    for path, body in (("/health", {"status": "ok", "service": "videoroll-v2"}),
                       ("/api/v1/health", {"status": "ok"}),
                       ("/ready", {"database": "ok"})):
        exact(ports, path, json_response(200, body))
        length = str(len(json.dumps(body, separators=(",", ":")).encode()))
        for port in ports:
            assert wire(port, "HEAD", path) == (200, None, "application/json", length, b""), path
            for method in ("POST", "OPTIONS"):
                assert wire(port, method, path) == (405, "GET,HEAD", None, "0", b""), (method, path)
    for path in ("/api/v1/ready", "/api/v2/health"):
        exact(ports, path, json_response(404, {"detail": "resource not found: unsupported route"}))
    print("PASS public probe status, method allowlists and route scope", flush=True)


def unauthorized_reads(ports):
    # Validate the handler boundary without a credential, including existing
    # and not-yet-implemented protected handlers. Public and worker endpoints
    # have separate contracts and are tested below.
    rows = json.loads((fixture.ROOT / "backend/c/contracts/legacy_routes.json").read_text())["routes"]
    import re
    for route in rows:
        path = route["path"]
        if (route["service"] != "orchestrator_api"
                or route["method"] != "GET"
                or route["c_migration_status"] != "implemented"
                or path in ("/auth/status", "/health", "/remote/auto/youtube")
                or path.startswith("/render-workers/v1/")):
            continue
        url = "/api/v1" + re.sub(r"{[^}]+}", MISSING, path)
        exact(ports, url, json_response(401, {"detail": "not authorized"}))
    exact(ports, "/api/v1/auth/status",
          json_response(200, {"password_set": False, "trusted": False}))
    exact(ports, "/api/v1/health", json_response(200, {"status": "ok"}))
    retired = {"detail": "Remote API query-token requests were removed; use POST JSON with Authorization: Bearer and Idempotency-Key."}
    exact(ports, "/api/v1/remote/auto/youtube", json_response(410, retired))
    print("PASS implemented anonymous read/auth boundaries", flush=True)


def canonical_workers(ports):
    # Rust remote_render/routes.rs::protocol uses 180 for the legacy /api/
    # prefix and 240 for native. Both are public capability discovery.
    features = ["worker_registration", "capability_report", "pull_claim",
                "lease_heartbeat", "progress", "log_tail", "range_download",
                "output_upload", "fencing", "retryable_failure", "cancel_poll"]
    for base, lease in (("/api/render-workers/v1", 180),
                        ("/render-workers/v1", 240)):
        exact(ports, base + "/protocol", json_response(
            200, {"protocol_version": 1, "render_spec_versions": [1],
                  "transfer_modes": ["http"], "features": features,
                  "lease_seconds": lease}))
        execution = base + "/executions/" + MISSING
        for tail in ("/artifacts/video_raw", "/cancel"):
            exact(ports, execution + tail,
                  json_response(401, {"detail": "not authorized"}))
        # Query<OutputProbe> extracts the required string before any auth.
        # Bare and empty values are valid strings, but duplicate fields are
        # rejected even when the caller has no valid worker credential.
        output = execution + "/output"
        missing = Response(400, "text/plain; charset=utf-8",
                           b"Failed to deserialize query string: missing field `fence_token`", ())
        duplicate = Response(400, "text/plain; charset=utf-8",
                             b"Failed to deserialize query string: duplicate field `fence_token`", ())
        unauthorized = json_response(401, {"detail": "not authorized"})
        for auth in ({}, {"Authorization": "Bearer " + "a" * 64}):
            for query in ("", "?", "?other=one", "?fence_token_extra=abc"):
                exact(ports, output + query, missing, auth)
            for query in ("?fence_token=abc&fence_token=xyz",
                          "?fence_token=&fence_token=",
                          "?fence%5Ftoken=abc&fence_token=xyz",
                          "?fence_token&fence_token=xyz"):
                exact(ports, output + query, duplicate, auth)
            for query in ("?fence_token", "?fence_token=", "?fence_token=abc",
                          "?fence%5Ftoken=abc", "?fence_token=abc&other=123"):
                exact(ports, output + query, unauthorized, auth)
    print("PASS canonical worker protocol and anonymous artifact/cancel fencing", flush=True)


def binary_ranges(ports, root):
    # A binary/raw byte fixture intentionally does not require a video decode.
    # This tests the transfer contract, not media validity.
    data = bytes(range(100))
    seeded = fixture.seed(root, hashlib.sha256(data).hexdigest(),
                          len(data), object_state="live")
    path = root / seeded["key"]
    path.parent.mkdir(parents=True)
    path.write_bytes(data)
    cases = [
        (None, 200, data, None),
        ("bytes=0-9", 206, data[:10], "bytes 0-9/100"),
        ("bytes=90-", 206, data[90:], "bytes 90-99/100"),
        ("bytes=-10", 206, data[90:], "bytes 90-99/100"),
        ("bytes=100-101", 400, None, None),
        ("bytes=0-1,3-4", 400, None, None),
        ("not-a-range", 400, None, None),
    ]
    for suffix in ("download", "stream"):
        url = "/api/v1/tasks/{task}/assets/{asset}/".format(**seeded) + suffix
        for range_header, status, raw, content_range in cases:
            headers = dict(AUTH)
            if range_header:
                headers["Range"] = range_header
            if status == 400:
                detail = {"detail": "invalid input: invalid or unsupported Range header"}
                length = len(json.dumps(detail, separators=(",", ":")).encode())
                expected = Response(400, "application/json", detail,
                                    (str(length), None, None, None))
            else:
                expected = Response(status, "video/mp4", raw,
                                    (str(len(raw)), content_range, "bytes", None))
            exact(ports, url, expected, headers, measure_media=True)
    print("PASS 14 binary download/stream Range scenarios, exact headers and bytes", flush=True)


def missing_resources(ports):
    task = "/api/v1/tasks/" + MISSING
    asset = task + "/assets/" + MISSING
    # Compare task-relative resources Rust and C already handle. The 501
    # dispatch gaps are covered by the separate precision migration test.
    for path in (task, task + "/assets", asset + "/download", asset + "/stream",
                 task + "/dubbing_jobs", task + "/playout-assets",
                 task + "/publish_batches", task + "/publish_meta",
                 task + "/publish_meta/draft", task + "/publish_review"):
        rust, c = compare(ports, path, AUTH)
        assert rust.status == c.status == 404 and rust == c, (path, rust, c)
    for path, detail in (
            ("/api/v1/render-management/executions/" + MISSING, "render execution not found"),
            (task + "/youtube_download_progress", "task not found"),
            (task + "/youtube_meta", "task not found")):
        exact(ports, path, json_response(404, {"detail": "resource not found: " + detail}), AUTH)
    print("PASS exact missing-resource status and detail assertions", flush=True)


def main():
    try:
        database = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-http-read-contract-") as directory:
            root = Path(directory)
            instances = []
            try:
                for binary in (fixture.RUST, fixture.C):
                    instances.append(fixture.start(binary, root, database))
                ports = [instance[2] for instance in instances]
                probes(ports)
                unauthorized_reads(ports)
                canonical_workers(ports)
                binary_ranges(ports, root)
                missing_resources(ports)
            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)
    print("PASS all covered read wire contracts exact", flush=True)


if __name__ == "__main__":
    main()
