#!/usr/bin/env python3
"""Isolated PG18 actual Rust/C run list/detail and event hydration."""
from urllib.parse import urlencode

from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER
from paired_read_fixture import JSON, paired_readers, request, same, snapshot

P="/subtitle/agents/runs"
R1="11111111-1111-4111-8111-000000000001"
R2="11111111-1111-4111-8111-000000000002"
R3="11111111-1111-4111-8111-000000000003"
R4="11111111-1111-4111-8111-000000000004"
R5="11111111-1111-4111-8111-000000000005"
TASK="22222222-2222-4222-8222-000000000001"
MISSING="33333333-3333-4333-8333-000000000001"

TABLES = ("tasks", "subtitle_jobs", "translation_agent_runs", "translation_agent_events",
          "operation_inbox", "vr2_events", "outbox_events")


def seed(fixture):
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
      VALUES('{TASK}','youtube','https://example.invalid/video','authorized','created','rust');
      INSERT INTO subtitle_jobs(id,task_id,status)
      VALUES('44444444-4444-4444-8444-000000000001','{TASK}','running');
      INSERT INTO translation_agent_runs
      (id,status,term,task_id,parent_agent_run_id,steps,result,started_at,finished_at,created_at,updated_at)
      VALUES
      ('{R1}','running','root','{TASK}',NULL,'[]','{{"created_at":"opaque"}}',
       '2026-01-01T05:30:00+05:30',NULL,'2026-01-01T00:00:00.123Z','2026-01-01T00:00:00.000999Z'),
      ('{R2}','failed','child','{TASK}','{R1}','{{"bad":"steps"}}','[]',
       '2026-01-01T00:00:00.123456Z','2026-01-01T00:00:01Z','2026-01-01T00:00:00Z','2026-01-01T00:00:00.001Z'),
      ('{R3}','succeeded','grandchild','{TASK}','{R2}','[{{"action":"original"}}]','{{"ok":true}}',
       '2026-01-01T00:00:00Z',NULL,'2026-01-01T00:00:00Z','2026-01-01T00:00:00.001Z'),
      ('{R4}','running','unassigned',NULL,NULL,'null','null',
       '2026-01-02T00:00:00Z',NULL,'2026-01-02T00:00:00Z','2026-01-02T00:00:00Z'),
      ('{R5}','running','orphan',NULL,'{MISSING}','[]','{{}}',
       '2026-01-03T00:00:00Z',NULL,'2026-01-03T00:00:00Z','2026-01-03T00:00:00Z');
      UPDATE translation_agent_runs SET subtitle_job_id='44444444-4444-4444-8444-000000000001' WHERE id='{R1}';
      INSERT INTO translation_agent_events(id,run_id,event,created_at) VALUES
      ('10000000-0000-4000-8000-000000000002','{R1}','{{"action":"second"}}','2026-01-01T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000001','{R1}','{{"action":"first"}}','2026-01-01T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000003','{R1}','[]','2026-01-02T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000004','{R2}','{{"action":"child-event"}}','2026-01-02T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000005','{R3}','{{"action":"ignored"}}','2026-01-02T00:00:00Z');""")


def forms(value):
    return (value, value.replace("-", ""), "{" + value + "}", "urn:uuid:" + value, "UrN:UuId:" + value)


def verify(ports, prefix, headers):
    count = 0

    def pair(path, status=200, auth=headers, media=JSON):
        nonlocal count
        rust, c = [request(p, prefix + path, auth, "GET") for p in ports]
        assert same(rust, c), (prefix, path, rust, c)
        assert rust[:2] == (status, media), (prefix, path, rust)
        count += 1
        return rust[2]

    def query(params, status=200):
        return pair(P + ("?" + urlencode(params) if params else ""), status)

    def invalid(q):
        return pair(P + "?" + q, 400, media="text/plain; charset=utf-8").decode("utf-8")

    rows = pair(P)
    assert [r["id"] for r in rows] == [R5, R4, R2, R3, R1]
    data = {r["id"]: r for r in rows}
    assert [e["action"] for e in data[R1]["steps"]]==["first","second"]
    assert data[R2]["steps"]==[{"action":"child-event"}] and data[R2]["result"]=={}
    assert data[R3]["steps"]==[{"action":"original"}]
    assert data[R1]["subtitle_job_status"]=="running" and data[R2]["subtitle_job_status"] is None
    assert data[R4]["steps"]==[] and data[R4]["result"]=={}
    assert data[R1]["created_at"]=="2026-01-01T00:00:00.123Z"
    assert data[R1]["updated_at"]=="2026-01-01T00:00:00.000999Z"
    assert data[R2]["started_at"]=="2026-01-01T00:00:00.123456Z"
    assert data[R1]["result"]=={"created_at":"opaque"} and data[R1]["finished_at"] is None
    assert all("checkpoint" not in x and "normalized_term" not in x for x in rows)

    for run in data:
        assert pair(P + "/" + run) == data[run]
    for spelling in forms(R1):
        assert pair(P + "/" + spelling) == data[R1]
    for spelling in forms(MISSING):
        assert pair(P + "/" + spelling, 404) == {"detail": "resource not found: agent run not found"}

    valid = [
        {"status":" running "},{"status":"　"},{"status":"failed"},
        {"status":"Running"},{"limit":1},{"limit":0},{"limit":999},{"offset":1},
        {"offset":-1},{"offset":1000001},{"task_id":TASK},{"task_id":MISSING},
        {"unassigned":"true"},{"summary":"true"},{"summary":"true","task_id":TASK},
        {"summary":"true","unassigned":"true"},{"include_descendants":"true"},
        {"include_descendants":"true","status":"running","limit":2},
        {"include_descendants":"true","status":"running","limit":1},
        {"include_descendants":"true","status":"failed"},
        {"include_descendants":"true","offset":-1},
    ]
    for params in valid:
        assert isinstance(query(params), list)
    assert [r["id"] for r in query({"include_descendants": "true"})] == [R4, R2, R3, R1]
    assert [r["id"] for r in query({"unassigned": "true"})] == [R5, R4]
    incompatible = [
        {"unassigned":"true","task_id":TASK},
        {"include_descendants":"true","summary":"true"},
        {"include_descendants":"true","offset":1},
        {"include_descendants":"true","unassigned":"true"},
        {"include_descendants":"true","task_id":TASK},
    ]
    for params in incompatible:
        assert query(params, 400) == {"detail": "invalid input: incompatible agent list filters"}
    for status in ("x" * 65, "run\u0085ning"):
        assert query({"status": status}, 400) == {"detail": "invalid input: invalid agent status filter"}

    for task in forms(TASK):
        assert query({"task_id": task}) == [data[R2], data[R3], data[R1]]
        summary = query({"task_id": task, "summary": "true", "limit": 2})
        assert summary == [dict(data[i], steps=[], result={}) for i in (R2, R3)]
    assert query({"task_id": MISSING.replace("-", "")}) == []
    assert pair(P + "?unknown=a&unknown=b") == rows

    error = "Failed to deserialize query string: "
    duplicates=[("status","running","failed"),("limit","1","bad"),
        ("include_descendants","false","bogus"),("task_id",TASK,"bad"),
        ("unassigned","false","bad"),("offset","0","bad"),("summary","true","bad")]
    for key, first, second in duplicates:
        q = urlencode([(key, first), (key, second)])
        assert invalid(q) == error + f"duplicate field `{key}`"
    for q, reason in (
        ("summary=TRUE", "summary: provided string was not `true` or `false`"),
        ("limit=bad", "limit: invalid digit found in string"),
        ("limit=1&limit=2&offset=bad","duplicate field `limit`"),
        ("status=&status=failed","duplicate field `status`"),
        ("limit=bad&limit=1","limit: invalid digit found in string"),
        ("status="+("x"*65)+"&limit=bad","limit: invalid digit found in string")):
        assert invalid(q) == error + reason

    for value in ("", "invalid", "abc", "ab-cd", "a" * 46, "not-a-uuid", "abcd" + R1[8:], "中"):
        body = invalid(urlencode({"task_id": value}))
        assert body.startswith(error + "task_id: UUID parsing failed: ")
        assert invalid(urlencode([("task_id", value), ("task_id", TASK)])) == body
        if value and value.isascii():
            path = P + "/" + value
            if prefix:
                assert pair(path, 404) == {"detail": "subtitle browser operation not found"}
            else:
                msg = pair(path, 400, media="text/plain; charset=utf-8")
                assert msg.startswith(b"Invalid URL: Cannot parse `run_id`")

    for path in (P, P + "/invalid", P + "/" + R1, P + "?task_id=invalid"):
        pair(path, 401, {})
        pair(path, 401 if prefix else 403, {next(iter(headers)): "wrong"})
    print(f"PASS {prefix or 'service'}: {count} exact GET pairs including UUID details and event hydration")


def main():
    with paired_readers("subtitle-service", TABLES, seed) as (f, api, service, _, _args):
        before = snapshot(f, TABLES)
        for ports, prefix, headers in ((api, "/api/v1", {API_HEADER: f.token}),
                                       (service, "", {SERVICE_HEADER: f.hmac})):
            verify(ports, prefix, headers)
            assert before == snapshot(f, TABLES)


if __name__ == "__main__":
    main()
