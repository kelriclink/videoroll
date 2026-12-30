#!/usr/bin/env python3
"""Browser-only grouped agent video directory on isolated PG18."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import sys
import time
from urllib.parse import urlencode
from uuid import uuid4

from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER, PATH as SAFE_PATH
from paired_read_fixture import JSON, paired_readers, request, same, snapshot

PATH = "/subtitle/agents/videos"
TABLES = ("tasks", "app_settings", "translation_agent_runs", "subtitle_jobs")


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def seed(f):
    ids=[str(uuid4()) for _ in range(8)]
    # One missing task row and one NULL group are intentional, and order
    # ties use stable UUID ordering with NULLS LAST.
    tasks=ids[:7]
    for i,t in enumerate(tasks):
        source=None if i==6 else "https://example.invalid/agent-url-"+str(i)
        meta=["{\"title\":\"ignored\"}","{}", "{\"title\":\" Direct Title \"}","{\"title\":\" \",\"meta\":{\"title\":\" Nested Title \"}}","{}","{}","{}"][i]
        f.sql("INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,publish_meta_json) VALUES("
           +",".join([literal(t),"'youtube'",literal(source) if source is not None else "NULL","'authorized'","'created'","'rust'",literal(meta)+"::jsonb"])+")")
    for i,title in ((0,'{"translated_title":"  中文视频 A ","source_title":"ignored"}'),(1,'{"translated_title":" ","source_title":"  Source Title B "}')):
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES("+literal("task.title."+tasks[i])+","+literal(title)+"::jsonb,1)")
    running,done,missing=[str(uuid4()) for _ in range(3)]
    f.sql("INSERT INTO subtitle_jobs(id,task_id,status) VALUES("+literal(running)+","+literal(tasks[0])+",'running'),("+literal(done)+","+literal(tasks[0])+",'succeeded')")
    values=[]
    def add(task,status="running",job=None,finished=False,stamp="2026-01-01T00:00:00.123456+00:00"):
        values.append("("+",".join([literal(str(uuid4())),literal(status),literal(task) if task else "NULL",literal(job) if job else "NULL",
            "'2026-01-01T01:00:00Z'" if finished else "NULL",literal(stamp)])+")")
    for job in (None,running,missing):add(tasks[0],job=job)
    add(tasks[0],job=done);add(tasks[0],finished=True)
    for status in ("succeeded","failed","interrupted","error","canceled","cancelled","skipped","partial","unknown"):add(tasks[0],status)
    for t in tasks[1:]:add(t,"succeeded",stamp="2026-01-02T05:30:00+05:30")
    add(ids[7],"running",stamp="2026-01-02T00:00:00Z")
    add(None,"failed",stamp="2026-01-02T00:00:00Z")
    f.sql("INSERT INTO translation_agent_runs(id,status,task_id,subtitle_job_id,finished_at,updated_at) VALUES"+",".join(values))
    return ids


def check_bounds(f, api, headers, task):
    def get():
        return request(api[1], "/api/v1" + PATH, headers, "GET")

    failure = (500, JSON, {"detail": "internal server error"})
    # Use only the private fixture SQL connection; a failed probe is not proof of a lock.
    with ThreadPoolExecutor(2) as pool:
        lock = pool.submit(f.sql, "BEGIN; LOCK TABLE translation_agent_runs IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(5); COMMIT;")
        try:
            for _ in range(50):
                if f.sql("SELECT EXISTS (SELECT FROM pg_locks WHERE relation='translation_agent_runs'::regclass "
                         "AND mode='AccessExclusiveLock' AND granted)") == "t":
                    break
                time.sleep(.03)
            else:
                raise AssertionError("fixture lock not acquired")
            start = time.monotonic()
            blocked = pool.submit(get)
            time.sleep(.15)
            assert not blocked.done()
            health_start = time.monotonic()
            assert request(api[1], "/health", {}, "GET") == (200, JSON, {"status":"ok", "service":"videoroll-v2"})
            assert time.monotonic() - health_start < 1.5
            assert blocked.result(timeout=6) == failure
            assert time.monotonic() - start < 5
            assert not lock.done()
        finally:
            lock.result(timeout=8)
    a, b = [request(port, "/api/v1" + PATH, headers, "GET") for port in api]
    assert same(a, b) and a[:2] == (200, JSON)
    pred = " WHERE id=" + literal(task)
    f.sql("UPDATE tasks SET source_url=repeat('x',4300000)" + pred)
    try:
        assert get() == failure
    finally:
        f.sql("UPDATE tasks SET source_url='https://example.invalid/agent-url-0'" + pred)


def main():
    default_c = Path(__file__).resolve().parents[1] / ".deps/cmake-debug/videoroll-c"
    os.environ.setdefault("VIDEOROLL_C_TEST_BINARY", str(default_c))
    baseline = "--baseline" in sys.argv[1:]
    if baseline:
        # The shared re-exec forwards only paired-reader arguments. Preserve the
        # legacy baseline flag across the same private namespace transition.
        if "--parent-netns" not in sys.argv[1:]:
            env = {"PATH": SAFE_PATH}
            for key in ("VIDEOROLL_RUST_TEST_BINARY", "VIDEOROLL_C_TEST_BINARY"):
                if key in os.environ:
                    env[key] = os.environ[key]
            argv = ["unshare", "-mn", "--propagation", "private", sys.executable, "-B", *sys.argv,
                    "--parent-netns", os.readlink("/proc/self/ns/net")]
            os.execvpe("unshare", argv, env)
        sys.argv.remove("--baseline")

    if baseline and "--require-raw-path-fidelity" in sys.argv[1:]:
        raise SystemExit("strict admission requires the current C implementation")
    with paired_readers("subtitle-service", TABLES, seed, strict_paths=True) as (f, api, service, ids, _):
        before = snapshot(f, TABLES)
        auth = {API_HEADER: f.token}
        signed = {SERVICE_HEADER: f.hmac}

        def pair(query="", headers=auth):
            return [request(port, "/api/v1" + PATH + query, headers, "GET") for port in api]

        valid=[{},{"limit":1},{"limit":0},{"limit":-10},{"limit":999},{"offset":1},{"offset":-1},{"offset":100001},
               {"limit":50,"offset":3},{"search":"中文视频"},{"search":"  中文视频　 "},{"search":"title"},{"search":"sOuRcE TITLE b"},
               {"search":"DIRECT TITLE"},{"search":"nested title"},{"search":"agent-url-5"},{"search":"独立调用"},{"search":ids[7][:8].upper()},
               {"search":"no-match"},{"search": "\u3000\t "},{"search":ids[0]},{"search":"x"*512},{"unknown":"ignored"},
               {"search":"'; DROP TABLE tasks;--"},{"search":"a&limit=1"},{"search":"a=b"},{"search":"中文"*85+"ab"},
               {"limit":9223372036854775807},{"offset":-9223372036854775808},{"limit":"+1"},{"search":""}]
        # Baseline prints exact framework errors; later require byte/body parity.
        negative=["?limit=bad","?limit=","?limit","?limit=%201","?limit=9223372036854775808","?limit=-9223372036854775809",
                  "?offset=bad","?offset=","?limit=1&limit=2","?offset=0&offset=1","?search=a&search=b",
                  "?limit=bad&limit=1","?search="+("x"*513),"?search=a%09b","?search=a%C2%85b","?search=a%00b","?search="+("%E4%B8%AD"*171),
                  "?limit=+1","?limit=%2B","?limit=1&%6cimit=2","?search=too%00long&offset=bad"]
        queries = ["?"+urlencode(q) if q else "" for q in valid]+["?%6cimit=1","?search=a%26limit%3D1","?search=a%3Db","?search","?limit=0000000000001"]+negative
        assert len(queries) == 57
        for query in queries:
            a,b=pair(query)
            assert a[0] == (400 if query in negative else 200), (query, a)
            if baseline:
                print("BASELINE", query[:82], a[0], a[2] if a[0] != 200 else "", b[0], flush=True)
                assert b == (501, JSON, {"detail":"C handler is not migrated yet"}), (query, b)
            else:
                assert same(a, b), (query, a, b)
            if not query:
                data={row["task_id"]:row for row in a[2]["videos"]}
                first=data[ids[0]]
                assert (first["total"],first["running"],first["succeeded"],first["issues"])==(14,3,1,9)
                assert first["title"]=="中文视频 A" and first["updated_at"]=="2026-01-01T00:00:00.123456+00:00"
                assert data[ids[1]]["title"]=="Source Title B" and data[ids[2]]["title"]=="Direct Title" and data[ids[3]]["title"]=="Nested Title"
                assert data[ids[7]]["title"]=="任务 "+ids[7][:8] and data[None]["title"]=="独立调用"
                assert a[2]["total"]==9 and a[2]["videos"][-2]["task_id"] is None
        for headers in ({}, {API_HEADER: "wrong"}):
            a, b = pair("?limit=bad", headers)
            assert same(a, b) and a[0] == 401, (a, b)
        for query in ("", "?limit=bad"):
            for headers, code in ((signed, 404), ({}, 401), ({SERVICE_HEADER: "bad"}, 403)):
                a, b = [request(port, PATH + query, headers, "GET") for port in service]
                assert same(a, b) and a[0] == code, (a, b)
        assert before == snapshot(f, TABLES)
        if not baseline:
            # Authorization precedes routing, which precedes query extraction.
            denied = (404, JSON, {"detail": "subtitle browser operation not found"})
            for suffix in ("%76ideos", "./videos", "/videos", "videos/", "Videos", "videos%3Fjunk"):
                path = "/api/v1/subtitle/agents/" + suffix
                expected = (404, None, b"") if suffix == "%76ideos" else denied
                for headers, result in ((auth, expected), ({}, (401, JSON, {"detail": "not authorized"}))):
                    for query in ("", "?limit=bad"):
                        for port in api:
                            actual = request(port, path + query, headers, "GET")
                            assert same(actual, result), (path, query, actual, result)
            print("PASS three raw aliases, slash/case/encoded question mark and auth precedence", flush=True)
            check_bounds(f, api, auth, ids[0])
            assert before == snapshot(f, TABLES)
            print("PASS SQL timeout, concurrent health, recovery, pre-transfer projection cap")
        print("PASS 57 grouped agent video queries, auth and unchanged DB")


if __name__ == "__main__":
    main()
