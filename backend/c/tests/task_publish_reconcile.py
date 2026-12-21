"""C compatibility test for original task read-time publish compensation."""
import json
import os
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlsplit
from urllib.request import Request, urlopen
from urllib.error import HTTPError
from uuid import uuid4

import psycopg

uri = os.environ["DATABASE_URL"]
db_name = urlsplit(uri).path.lstrip("/")
assert urlsplit(uri).hostname == "127.0.0.1"
assert db_name.startswith("videoroll_task_publish_reconcile")


def db():
    return psycopg.connect(uri)


def get(path):
    req = Request(
        "http://127.0.0.1:18080/api/v1" + path,
        headers={"x-videoroll-v2-internal-token": os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]},
    )
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as error:
        response = error
    with response:
        return response.status, json.loads(response.read())


def seed(status="failed", owner="rust", receipt="BV-fixture", state="published",
         response=None, platform="bilibili"):
    task_id, job_id = uuid4(), uuid4()
    with db() as connection:
        connection.execute(
            "INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,error_code,error_message) "
            "VALUES(%s,'local','own',%s,%s,'OLD_ERROR','old error')",
            (task_id, status, owner),
        )
        connection.execute(
            "INSERT INTO publish_jobs(id,task_id,platform,state,external_id,response_json,finished_at,updated_at) "
            "VALUES(%s,%s,%s,%s,%s,%s::jsonb,now()-interval '2 hours',now()-interval '2 hours')",
            (job_id, task_id, platform, state, receipt, json.dumps(response or {"fixture": "keep"})),
        )
    return task_id, job_id


def snapshot(table):
    with db() as connection:
        return connection.execute("SELECT to_jsonb(x) FROM " + table + " x ORDER BY 1").fetchall()


def read(task_id):
    with db() as connection:
        return connection.execute(
            "SELECT status::text,error_code,error_message,updated_at FROM tasks WHERE id=%s",
            (task_id,),
        ).fetchone()


detail = seed()
listing = seed(status="rendered")
filtered = seed(status="approved")
many = seed(platform="douyin", receipt="post-123")
canceled = seed(status="canceled")
paused = seed(status="canceled")
published = seed(status="published")
python = seed(owner="python")
unverified = seed(receipt=None)
blank = seed(receipt="  ")
unknown = seed(state="unknown")
submitted = seed(state="submitted")
unconfirmed = seed(response={"receipt_verified": False})
batch = seed()
historical_batch = seed()
leased = seed()
active = seed()
newer = seed()
pending = seed()
outbox = seed()
conflict = seed()
held = seed()
pending_download = seed()

with db() as connection:
    connection.execute("UPDATE tasks SET stopped_status='rendered' WHERE id=%s", (paused[0],))
    for item, active_batch in ((batch, True), (historical_batch, False)):
        batch_id = uuid4()
        connection.execute(
            "INSERT INTO publish_batches(id,task_id,state,expected_targets) VALUES(%s,%s,'succeeded','[]')",
            (batch_id, item[0]),
        )
        if active_batch:
            connection.execute("UPDATE tasks SET active_publish_batch_id=%s WHERE id=%s", (batch_id, item[0]))
    connection.execute(
        "UPDATE publish_jobs SET lease_owner='fixture',lease_until=now()+interval '1 hour' WHERE id=%s",
        (leased[1],),
    )
    for item, workflow_state in ((active, "running"), (newer, "succeeded")):
        connection.execute(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(%s,%s,1,%s,'publish')",
            (uuid4(), item[0], workflow_state),
        )
    connection.execute(
        "INSERT INTO operation_inbox(id,operation_key,status,request_json) VALUES(%s,%s,'processing','{}')",
        (uuid4(), "publish-job:" + str(pending[1])),
    )
    connection.execute(
        "INSERT INTO operation_inbox(id,operation_key,status,request_json) VALUES(%s,%s,'pending',%s::jsonb)",
        (uuid4(), "youtube-download:" + str(pending_download[0]),
         json.dumps({"task_id": str(pending_download[0])})),
    )
    connection.execute(
        "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) "
        "VALUES(%s,'publish.dispatch','publish_job',%s,'social_publisher.process_job','{}',%s,'pending')",
        (uuid4(), str(outbox[1]), "publish-job:" + str(outbox[1])),
    )
    connection.execute(
        "INSERT INTO publish_jobs(id,task_id,platform,state,external_id) VALUES(%s,%s,'douyin','unknown',NULL)",
        (uuid4(), conflict[0]),
    )
    connection.execute(
        "INSERT INTO publish_jobs(id,task_id,platform,state,external_id,finished_at) "
        "VALUES(%s,%s,'bilibili','published','BV-other',now()-interval '1 hour')",
        (uuid4(), many[0]),
    )

tables = ("publish_jobs", "publish_batches", "operation_inbox", "outbox_events", "pipeline_runs")
original = {table: snapshot(table) for table in tables}
protected = [canceled, paused, published, python, unverified, blank, unknown, submitted,
             unconfirmed, batch, historical_batch, leased, active, newer, pending,
             outbox, conflict, pending_download]
before = {item[0]: read(item[0]) for item in protected}

# A held task row is skipped. A conflicting physical-ledger lock returns the
# stored task state without waiting or changing any publication ledger.
with db() as lock:
    lock.execute("SELECT id FROM tasks WHERE id=%s FOR UPDATE", (held[0],))
    assert get("/tasks/" + str(held[0]))[1]["status"] == "FAILED"
    assert read(held[0])[0] == "failed"
with db() as lock:
    lock.execute("LOCK TABLE publish_jobs IN ROW EXCLUSIVE MODE")
    assert get("/tasks/" + str(detail[0]))[1]["status"] == "FAILED"
assert read(detail[0])[0] == "failed"

# Filter and limit happen before compensation, and repaired rows are removed
# from that page without refilling it.
status, body = get("/tasks?status=APPROVED&limit=1")
assert status == 200 and body == [], (status, body)
assert read(filtered[0])[:3] == ("published", None, None)
status, body = get("/tasks?status=RENDERED&limit=100")
assert status == 200 and str(listing[0]) not in {row["id"] for row in body}
assert read(listing[0])[:3] == ("published", None, None)

with ThreadPoolExecutor(max_workers=4) as pool:
    results = list(pool.map(lambda _: get("/tasks/" + str(detail[0])), range(4)))
assert all(code == 200 for code, _ in results)
for task_id, _ in (detail, many, held):
    code, body = get("/tasks/" + str(task_id))
    assert code == 200 and body["status"] == "PUBLISHED" and body["error_code"] is None, (code, body)
    assert read(task_id)[:3] == ("published", None, None)
    saved = read(task_id)
    assert get("/tasks/" + str(task_id))[0] == 200 and read(task_id) == saved

for task_id, _ in protected:
    code, body = get("/tasks/" + str(task_id))
    if task_id == python[0]:
        # The original V1 read adapter exposes the legacy task row; the
        # ownership gate applies to mutations, not reads.
        assert code == 200 and body["id"] == str(task_id), (code, body)
    else:
        assert code == 200, (code, body)
    assert read(task_id) == before[task_id], (task_id, read(task_id), before[task_id])

assert {table: snapshot(table) for table in tables} == original
print("PASS: C task list/detail compensation, filter/page semantics, receipt and ownership fences, concurrency, and no publication/ledger replay")
