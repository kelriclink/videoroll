#!/usr/bin/env python3
"""Browser GET wildcard refusal and standalone YouTube HMAC boundary.

Actual paired Rust/C API + standalone youtube-ingest roles, isolated PG18,
synthetic source rows, no network/platform/yt-dlp. Direct LWS raw alias
mismatches are a known cutover blocker, not accepted contract parity.
"""
import argparse
from contextlib import ExitStack
import http.client
import json
import os
from pathlib import Path
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import (
    API_HEADER, SERVICE_HEADER, Fixture, PATH, namespace_check, start, stop, wire,
)
from routes_contract_youtube import ALIASES, CANONICAL

JSON = "application/json"
PREFIX = "/api/v1"
DENIED = (404, JSON, {"detail": "youtube browser operation not found"})
NOT_FOUND = (404, JSON, {"detail": "Not Found"})
UNAUTHORIZED = (401, JSON, {"detail": "not authorized"})
MISSING = (401, JSON, {"detail": "internal service credentials required"})
INVALID = (403, JSON, {"detail": "invalid internal service credentials"})


def request(port, path, headers, method):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request(method, path, headers=headers)
        response = conn.getresponse()
        assert response.getheader("Location") is None
        media = response.getheader("Content-Type")
        data = response.read(1048577)
        assert len(data) <= 1048576
        if method == "HEAD":
            assert not data
        elif media == JSON:
            data = json.loads(data)
        return response.status, media, data
    finally:
        conn.close()


def reader(f):
    f.sql(f"""CREATE ROLE source_reader LOGIN PASSWORD '{f.password}';
        ALTER ROLE source_reader SET default_transaction_read_only = on;
        GRANT SELECT ON youtube_sources TO source_reader;""")
    url = f.db.replace("//postgres:", "//source_reader:")
    assert url != f.db
    return url


def seed(f):
    ids=[str(uuid4()) for _ in range(3)]
    f.sql(f"""INSERT INTO youtube_sources(id,source_type,source_id,source_url,display_name,license,proof_url,enabled,auto_process,scan_interval_minutes,scan_limit,
      scan_lock_owner,scan_lock_until,last_scan_started_at,last_scan_finished_at,last_nonempty_scan_finished_at,
      last_scan_discovered_count,last_scan_created_count,last_scan_started_pipeline_count,last_scan_skipped_duplicates,last_scan_error,last_nonempty_discovered_count,
      total_scan_count,total_failed_scan_count,total_created_count,total_started_pipeline_count,created_at,updated_at) VALUES
      ('{ids[0]}','channel','UC12345678901234567890','  ','Fixture channel','own',NULL,true,true,60,20,'fixture','2099-01-01','2025-01-01T01:02:03Z',NULL,'2025-01-01T08:02:04.123456+08:00',5,3,2,1,NULL,5,12,2,3,2,'2025-01-02T03:04:05.123456+08:00','2025-01-02T03:04:05.123Z'),
      ('{ids[1]}','playlist','PL12345678901234567890',NULL,NULL,'cc','https://example.invalid/license',false,false,120,9,'fixture','2000-01-01','2025-01-01T01:02:03.120000Z','2025-01-01T01:03:03.000001Z',NULL,0,0,0,0,'fixture error',0,3,1,0,0,'2025-01-03T01:02:03Z','2025-01-03T01:02:03.100000Z'),
      ('{ids[2]}','channel','UC22222222222222222222','https://example.invalid/fixture','Fixture exact URL','authorized',NULL,true,false,45,2,NULL,NULL,NULL,NULL,NULL,0,0,0,0,NULL,0,0,0,0,0,'2024-12-31T23:59:59-05:00','2025-01-01T10:00:01.123400+05:00');""")
    return ids


def snapshot(f):
    # Full rows, including queue receipts and leases even if counts stay equal.
    tables = ("youtube_sources", "tasks", "ingested_videos", "pipeline_runs",
              "vr2_workflows", "vr2_events", "operation_inbox", "outbox_events", "app_settings")
    fields = [f"'{table}', (SELECT jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)) FROM {table} t)"
              for table in tables]
    return f.sql("SELECT jsonb_build_object(" + ",".join(fields) + ")::text")


def same(a, b):
    return a[:2] == b[:2] and wire(a[2], b[2])


def run(f, api, service, ids, before):
    browser = {API_HEADER: f.token}
    internal = {SERVICE_HEADER: f.hmac}
    count = 0

    def exact(ports, path, headers, expected, method="GET"):
        nonlocal count
        for port in ports:
            actual = request(port, path, headers, method)
            assert same(actual, expected), (method, path, actual, expected)
        count += 1

    canonical = request(api[0], PREFIX + CANONICAL, browser, "GET")
    assert canonical[:2] == (200, JSON)
    rows = canonical[2]
    assert [r["id"] for r in rows] == [ids[1], ids[0], ids[2]]
    assert [r["scan_running"] for r in rows] == [False, True, False]
    assert [r["source_url"] for r in rows] == [
        "https://www.youtube.com/playlist?list=PL12345678901234567890",
        "https://www.youtube.com/channel/UC12345678901234567890",
        "https://example.invalid/fixture",
    ]
    assert rows[0]["last_scan_finished_at"] == "2025-01-01T01:03:03.000001Z"
    assert rows[1]["created_at"] == "2025-01-01T19:04:05.123456Z"
    assert rows[2]["last_scan_started_at"] is None
    for ports, prefix, auth in ((api, PREFIX, browser), (service, "", internal),
                                (api, PREFIX, {"Authorization": "Bearer " + f.token})):
        for suffix in ("", "?limit=1", "?ignored=%2F..%2F%3F&limit=-1"):
            exact(ports, prefix + CANONICAL + suffix, auth, canonical)

    detail = CANONICAL + "/" + ids[0]
    denied = (detail, CANONICAL + "/", "/youtube/scan", "/youtube/ingest", detail + "/scan",
              detail + "/scan/start", "/youtube/unknown", CANONICAL + "%3Fjunk",
              CANONICAL + "%23junk", CANONICAL + "%25", "/youtube/%FF",
              "/youtube/https:%2F%2Fexample.invalid")
    for path in denied:
        exact(api, PREFIX + path, browser, DENIED)
        exact(api, PREFIX + path, {}, UNAUTHORIZED)
    for auth in ({}, internal, {"Authorization": "Bearer " + f.hmac}, {API_HEADER: "wrong"}):
        exact(api, PREFIX + CANONICAL, auth, UNAUTHORIZED)
    for path in (CANONICAL, detail):
        for auth, expected in (({}, MISSING), (browser, MISSING), ({SERVICE_HEADER: "wrong"}, INVALID)):
            exact(service, path, auth, expected)
    for path in (*denied, "/subtitle/settings", "/bilibili/auth/me"):
        exact(service, path, internal, NOT_FOUND)
    exact(service, "/health", {}, (200, JSON, {"status": "ok"}))
    exact(service, "/health", {}, (404, JSON, b""), "HEAD")
    exact(service, "/health", {}, NOT_FOUND, "POST")
    for path in (CANONICAL, detail):
        exact(service, path, internal, (404, JSON, b""), "HEAD")
    assert snapshot(f) == before

    blockers = []
    for ports, prefix, auth in ((api, PREFIX, browser), (service, "", internal)):
        for path in ALIASES:
            target = prefix + path
            exact(ports, target, {}, UNAUTHORIZED if prefix else MISSING)
            if not prefix:
                exact(ports, target, {SERVICE_HEADER: "wrong"}, INVALID)
            expected = NOT_FOUND
            if prefix:
                expected = (404, None, b"") if path == "/youtube/%73ources" else DENIED
            rust, c = [request(port, target, auth, "GET") for port in ports]
            assert same(rust, expected), (target, rust, expected)
            if not same(rust, c):
                # Only the documented normalization to the exact list is known.
                assert same(c, canonical), (target, c)
                blockers.append((target, rust[0], c[0]))
            else:
                count += 1
    assert snapshot(f) == before
    f.sql("DELETE FROM youtube_sources WHERE id IN (" + ",".join(f"'{i}'::uuid" for i in ids) + ")")
    empty = snapshot(f)
    exact(api, PREFIX + CANONICAL, browser, (200, JSON, []))
    exact(service, CANONICAL, internal, (200, JSON, []))
    assert snapshot(f) == empty
    print(f"PASS {count} matched pairs including empty lists; nine table snapshots unchanged")
    print("RAW PATH BLOCKERS (Rust status, C status):", blockers, flush=True)
    return blockers, empty


def main():
    if not __debug__:
        raise SystemExit("assertions required")
    parser = argparse.ArgumentParser()
    parser.add_argument("--rust", type=Path, default=os.getenv("VIDEOROLL_RUST_TEST_BINARY"))
    parser.add_argument("--c", type=Path, default=os.getenv("VIDEOROLL_C_TEST_BINARY"))
    parser.add_argument("--parent-netns")
    parser.add_argument("--require-raw-path-fidelity", action="store_true")
    args = parser.parse_args()
    binaries = (args.rust, args.c)
    if not all(b and b.is_file() and os.access(b, os.X_OK) for b in binaries):
        parser.error("provide executable --rust and --c binaries")
    rust, c = [b.resolve() for b in binaries]
    assert not rust.samefile(c)
    if not args.parent_netns:
        argv = ["unshare", "-mn", "--propagation", "private", sys.executable, "-B", __file__,
                "--parent-netns", os.readlink("/proc/self/ns/net"), "--rust", str(rust), "--c", str(c)]
        if args.require_raw_path_fidelity:
            argv.append("--require-raw-path-fidelity")
        os.execvpe("unshare", argv, {"PATH": PATH})
    with tempfile.TemporaryDirectory(prefix="vr-yt-read-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            db = reader(f)
            ids = seed(f)
            before = snapshot(f)
            with ExitStack() as stack:
                ports = []
                for service in (False, True):
                    for label, binary in (("rust", rust), ("c", c)):
                        label += "-service" if service else "-api"
                        inst = start(binary, label, service, f, role="youtube-ingest", db=db)
                        stack.callback(stop, inst, f)
                        ports.append(inst[2])
                blockers, empty = run(f, ports[:2], ports[2:], ids, before)
            assert snapshot(f) == empty
        finally:
            f.close()
    print("PASS private PG18 cleanup and four traced HTTP roles", flush=True)
    if args.require_raw_path_fidelity and blockers:
        raise SystemExit("raw path admission is still not qualified")


if __name__ == "__main__":
    main()
