#!/usr/bin/env python3
"""Browser GET wildcard refusal and standalone YouTube HMAC boundary.

Actual paired Rust/C API + standalone youtube-ingest roles, isolated PG18,
synthetic source rows, no external network/platform/yt-dlp. Require raw
alias parity in default and strict runs.
"""
import http.client
import json
import socket
import time
from uuid import uuid4

from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER
from paired_read_fixture import JSON, paired_readers, request, same, snapshot
from routes_contract_youtube import ALIASES, CANONICAL

PREFIX = "/api/v1"
DENIED = (404, JSON, {"detail": "youtube browser operation not found"})
NOT_FOUND = (404, JSON, {"detail": "Not Found"})
UNAUTHORIZED = (401, JSON, {"detail": "not authorized"})
MISSING = (401, JSON, {"detail": "internal service credentials required"})
INVALID = (403, JSON, {"detail": "invalid internal service credentials"})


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


TABLES = ("youtube_sources", "tasks", "ingested_videos", "pipeline_runs", "vr2_workflows",
          "vr2_events", "operation_inbox", "outbox_events", "app_settings")


def fragmented_keepalive(port, prefix, auth, canonical):
    # Keep the same socket across a normal GET, two aliases and recovery.
    # Split inside an escape and before the query. No header can authorize
    # a different raw path; test both directions with X-Original-URI.
    with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        for parts, expected in (
            ((CANONICAL, "?q=%3F%2F"), canonical),
            (("/youtube/%7", "3ources?limit=1"), (404, None, b"") if prefix else NOT_FOUND),
            (("/youtube/", "/sources"), DENIED if prefix else NOT_FOUND),
            (("/youtube/", "sources"), canonical),
        ):
            original = "/youtube/./sources" if expected is canonical else CANONICAL
            headers = {**auth, "Host": "127.0.0.1", "X-Original-URI": prefix + original}
            sock.sendall(f"GET {prefix}{parts[0]}".encode())
            time.sleep(.03)
            fields = "".join(f"{k}: {v}\r\n" for k, v in headers.items())
            sock.sendall(f"{parts[1]} HTTP/1.1\r\n{fields}\r\n".encode())
            with http.client.HTTPResponse(sock) as response:
                response.begin()
                media = response.getheader("Content-Type")
                body = response.read(1048577)
                assert len(body) <= 1048576 and response.getheader("Location") is None
                actual = response.status, media, json.loads(body) if media == JSON else body
                assert same(actual, expected), (prefix, parts, actual, expected)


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
    denied = (detail, CANONICAL + "/", "/youtube/Sources", "/youtube/scan", "/youtube/ingest", detail + "/scan",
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
    assert snapshot(f, TABLES) == before

    for ports, prefix, auth in ((api, PREFIX, browser), (service, "", internal)):
        for path in ALIASES:
            target = prefix + path
            exact(ports, target, {}, UNAUTHORIZED if prefix else MISSING)
            if not prefix:
                exact(ports, target, {SERVICE_HEADER: "wrong"}, INVALID)
            expected = NOT_FOUND
            if prefix:
                expected = (404, None, b"") if path == "/youtube/%73ources" else DENIED
            exact(ports, target, auth, expected)
        for port in ports:
            fragmented_keepalive(port, prefix, auth, canonical)
        count += 4
    assert snapshot(f, TABLES) == before
    f.sql("DELETE FROM youtube_sources WHERE id IN (" + ",".join(f"'{i}'::uuid" for i in ids) + ")")
    empty = snapshot(f, TABLES)
    exact(api, PREFIX + CANONICAL, browser, (200, JSON, []))
    exact(service, CANONICAL, internal, (200, JSON, []))
    assert snapshot(f, TABLES) == empty
    print(f"PASS {count} matched pairs including empty lists; nine table snapshots unchanged")
    print("PASS eight raw aliases, fragmented keep-alive and untrusted URI headers", flush=True)


def main():
    with paired_readers("youtube-ingest", TABLES, seed, strict_paths=True) as (f, api, service, ids, _):
        run(f, api, service, ids, snapshot(f, TABLES))


if __name__ == "__main__":
    main()
