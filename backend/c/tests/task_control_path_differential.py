#!/usr/bin/env python3
"""Exact Rust/C task stop/resume Path contract and unchanged transactional effects."""
import json
from datetime import datetime
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

import source_recovery_differential as fixture


def call(port, path, *, auth=True, body=None, raw=False):
    headers = {"x-videoroll-v2-internal-token": fixture.TOKEN} if auth else {}
    if body is not None:
        headers["Content-Type"] = "application/json"
    req = Request(f"http://127.0.0.1:{port}/api/v1{path}",
                  headers=headers, data=body, method="POST")
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as error:
        response = error
    with response:
        payload = response.read()
        return response.status, response.headers.get("Content-Type"), payload if raw else json.loads(payload)


def path(value, action):
    return f"/tasks/{value}/actions/{action}"


def spellings(identifier):
    return (identifier, identifier.upper(), identifier.replace("-", ""),
            "%7B" + identifier + "%7D", "URN:UUID:" + identifier.upper())


def task_state(task):
    return fixture.sql(f"SELECT status::text||':'||coalesce(stopped_status::text,'')||':'||runtime_owner FROM tasks WHERE id='{task}'")


def snapshot(task):
    return fixture.sql(f"SELECT to_jsonb(t)::text FROM tasks t WHERE t.id='{task}'")


def insert_task(task, status="downloaded", owner="python"):
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at,updated_at)
       VALUES('{task}','local','own','{status}','{owner}','2026-01-01T00:00:00.001Z','2026-01-01T00:00:00.123450Z')""")


def comparable_success(reply, task, status, stopped):
    code, content, payload = reply
    assert (code,content) == (200,"application/json"), reply
    assert payload["id"] == task and payload["status"] == status
    assert payload["stopped_status"] == stopped
    assert payload["created_at"] == "2026-01-01T00:00:00.001Z"
    updated = payload["updated_at"]
    assert updated.endswith("Z")
    stored = json.loads(snapshot(task))["updated_at"]
    assert datetime.fromisoformat(updated) == datetime.fromisoformat(stored)
    # Each independent mutation generates its own current time and task ID.
    return {k:v for k,v in payload.items() if k not in ("id","updated_at")}


def main():
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-task-control-path-") as d:
            instances = []
            try:
                for binary in (fixture.RUST, fixture.C):
                    instances.append(fixture.start(binary, Path(d), db))
                ports = [p[2] for p in instances]
                missing, published, protected = (str(uuid4()) for _ in range(3))
                insert_task(published, "published", "rust")
                insert_task(protected)
                before = {task:snapshot(task) for task in (published,protected)}
                exact = 0
                for action in ("stop","resume"):
                    for value in spellings(missing):
                        replies = [call(port, path(value,action), raw=True) for port in ports]
                        assert replies[0] == replies[1] == (404,"application/json",b'{"detail":"resource not found: task not found"}'), replies
                        exact += 1
                    for value in spellings(published):
                        replies = [call(port,path(value,action),raw=True) for port in ports]
                        expected = ("V2 task cannot be stopped in its current state" if action=="stop" else "V2 task was not stopped by task controls")
                        assert replies[0] == replies[1] == (409,"application/json",json.dumps({"detail":"conflict: "+expected},separators=(",",":")).encode()),replies
                        exact += 1
                    for value in ("not-a-uuid","bad","0"*31,"0"*33,"0"*36,
                                  "00000000-0000-0000-0000-00000000009g",
                                  "00000000-0000-0000-0000-00000000009",
                                  "00000000-0000-0000-00000000-00000099",
                                  "00000000-0000-0000-000000000000",
                                  "%7B00000000-0000-0000-0000-00000000009g%7D",
                                  "urn:uuid:00000000-0000-0000-0000-00000000009",
                                  "0"*50+"g","bad%E4%B8%AD","%6eot-a-uuid"):
                        replies = [call(port,path(value,action),raw=True) for port in ports]
                        assert replies[0] == replies[1],(value,action,replies)
                        assert replies[0][:2] == (400,"text/plain; charset=utf-8")
                        assert replies[0][2].startswith(b"Invalid URL: Cannot parse `id`")
                        exact += 1
                    for value in ("not-a-uuid",protected,protected.replace("-","")):
                        replies = [call(port,path(value,action),auth=False,raw=True) for port in ports]
                        assert replies[0] == replies[1] == (401,"application/json",b'{"detail":"not authorized"}')
                        exact += 1
                assert before == {task:snapshot(task) for task in before}
                print(f"PASS {exact} exact raw negative/auth cases; no task state or timestamp change",flush=True)

                # Real historical tasks, canonical and alternate UUIDs normalize
                # to the same row. No body extractor: malformed JSON remains ignored.
                for index in range(5):
                    task_ids = [str(uuid4()),str(uuid4())]
                    states = []
                    for port,task in zip(ports,task_ids):
                        insert_task(task)
                        spelling = spellings(task)[index]
                        stopped = comparable_success(call(port,path(spelling,"stop"),body=b"{oops"),
                                                     task,"CANCELED","DOWNLOADED")
                        assert task_state(task) == "canceled:downloaded:python"
                        # Idempotent stop must not stamp a second update.
                        prior = snapshot(task)
                        comparable_success(call(port,path(spelling,"stop")),task,"CANCELED","DOWNLOADED")
                        assert snapshot(task) == prior
                        resumed = comparable_success(call(port,path(spelling,"resume"),body=b"{oops"),
                                                     task,"DOWNLOADED",None)
                        assert task_state(task) == "downloaded::python"
                        states.append((stopped,resumed))
                    assert states[0] == states[1], states
                print("PASS 5 historical paired stop/idempotent-stop/resume sequences; stable DTO fields exact",flush=True)

                # Real native reversible workflow with pending subtitle Stage Job.
                states=[]
                for port in ports:
                    task,run,job=(str(uuid4()) for _ in range(3))
                    insert_task(task, owner="rust")
                    fixture.sql(f"""INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage)
                      VALUES('{run}','{task}',1,'rust-v2','videoroll.rust.pipeline','running','subtitle');
                      INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status)
                      VALUES('{job}','precision:task-control:{job}','rust-v2','{task}','{run}','subtitle',1,'pending')""")
                    stopped = comparable_success(call(port,path(task.replace("-",""),"stop")),task,"CANCELED","DOWNLOADED")
                    assert fixture.sql(f"SELECT state FROM pipeline_runs WHERE id='{run}'") == "paused"
                    assert fixture.sql(f"SELECT status FROM operation_inbox WHERE id='{job}'") == "pending"
                    resumed = comparable_success(call(port,path("URN:UUID:"+task.upper(),"resume")),task,"DOWNLOADED",None)
                    assert fixture.sql(f"SELECT state FROM pipeline_runs WHERE id='{run}'") == "running"
                    assert fixture.sql(f"SELECT status FROM operation_inbox WHERE id='{job}'") == "pending"
                    event_rows = fixture.sql(f"SELECT kind||':'||details::text FROM workflow_events WHERE workflow_id='{run}' ORDER BY created_at")
                    assert event_rows.splitlines() == ['workflow.legacy_task_stopped:{"from_status": "DOWNLOADED"}','workflow.legacy_task_resumed:{"restored_status": "DOWNLOADED"}']
                    states.append((stopped,resumed,event_rows))
                assert states[0]==states[1]
                print("PASS native simple stop + URN resume, same operation ID and two verified transition events",flush=True)
            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
