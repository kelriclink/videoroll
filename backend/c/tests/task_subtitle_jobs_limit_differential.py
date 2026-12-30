#!/usr/bin/env python3
"""Private actual Rust/C orchestrator subtitle job list GET limit differential."""
from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER
from paired_read_fixture import JSON, paired_readers, request, same, snapshot
import subtitle_job_get_differential as jobs

PATH = f"/api/v1/tasks/{jobs.TASK}/subtitle_jobs"
# Rust read_visible_task also projects title and upload state.
TABLES = jobs.TABLES + ("app_settings", "publish_jobs")


def seed(fixture):
    jobs.seed(fixture)
    # Historical jobs ensure default 50 is observable rather than equal to
    # the whole list. UUIDs and timestamps are synthetic, no work dispatched.
    fixture.sql(f"""INSERT INTO subtitle_jobs(id,task_id,status,progress,created_at,updated_at)
        SELECT md5('fixture-history:'||n)::uuid,'{jobs.TASK}','queued',0,
            '2026-01-01'::timestamptz + n * interval '1 second','2026-01-01'::timestamptz
        FROM generate_series(1,51) n;""")


def main():
    with paired_readers("subtitle-service", TABLES, seed) as (f, api, service, _, _args):
        before = snapshot(f, TABLES)

        def pair(suffix="", auth=True):
            headers = {API_HEADER: f.token} if auth else {}
            a, b = [request(p, PATH + suffix, headers, "GET") for p in api]
            assert same(a, b), (suffix, a[:2], b[:2])
            status, media, body = a
            assert media == ("text/plain; charset=utf-8" if status == 400 else JSON)
            return status, body.decode("utf-8") if status == 400 else body

        status, all_rows = pair("?limit=500")
        assert status == 200 and len(all_rows) == 54
        assert [r["id"] for r in all_rows[:3]] == [jobs.RUNNING,jobs.NATIVE,jobs.LEGACY]
        assert [(r["status"],r["progress"]) for r in all_rows[:3]] == [
            ("running",0),("succeeded",100),("failed",37)]
        assert all_rows[2]["error_message"] == "synthetic failure"
        assert set(all_rows[0]) == {"id","task_id","status","progress","error_message","created_at","updated_at"}
        assert pair() == (200,all_rows[:50])
        assert pair("?limit=0") == (200,all_rows[:1])
        zeros = "0"*100
        for raw,n in ((zeros+"1",1),(zeros+"2",2),(zeros,1),
                      ("-"+zeros+"1",1),("-"+zeros,1),
                      (zeros+"9223372036854775807",500),
                      ("-"+zeros+"9223372036854775808",1),
                      ("%2B"+zeros+"2",2)):
            assert pair("?limit="+raw) == (200,all_rows[:n])
        assert pair("?ignored=1&ignored=2&limit="+zeros+"2") == (200,all_rows[:2])
        for raw,why in ((zeros+"9223372036854775808","limit: number too large to fit in target type"),
                        ("-"+zeros+"9223372036854775809","limit: number too small to fit in target type"),
                        ("bad&limit=1","limit: invalid digit found in string"),
                        ("&limit=1","limit: cannot parse integer from empty string"),
                        ("1&limit=bad","duplicate field `limit`"),
                        (zeros+"1&limit=2","duplicate field `limit`")):
            assert pair("?limit="+raw) == (400,"Failed to deserialize query string: "+why)
        assert pair(auth=False)[0] == 401
        # This task list belongs to the main API, not the subtitle service.
        for port in service:
            assert request(port, PATH.removeprefix("/api/v1"), {SERVICE_HEADER: f.hmac}, "GET") == (
                404, JSON, {"detail": "Not Found"})
        assert snapshot(f, TABLES) == before
        print("PASS actual Rust/C task subtitle jobs limit: 54 rows, default50, 8 padded i64, 6 typed/duplicate errors, auth, unchanged rows")


if __name__ == "__main__":
    main()
