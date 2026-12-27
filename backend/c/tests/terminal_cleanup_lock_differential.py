"""Compare the terminal cleanup lease with actual Rust on a private database."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from datetime import datetime, timezone, timedelta
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import json
import os
import re
import subprocess
import tempfile

import source_recovery_differential as f
from bilibili_p2_admission_differential import init

KEY="orchestrator.storage_resource_cleanup"
PATH="/api/v1/maintenance/storage/cleanup-terminal"


def request(port, method="POST"):
    headers={"x-videoroll-v2-internal-token":f.TOKEN}
    try:
        result=urlopen(Request(f"http://127.0.0.1:{port}{PATH}",method=method,headers=headers),timeout=20)
    except HTTPError as error:
        result=error
    with result:
        return result.status,json.load(result)


def seed(value):
    f.sql("DELETE FROM app_settings WHERE key="+f.literal(KEY))
    if value is not None:
        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES("+f.literal(KEY)+","+
              f.literal(json.dumps(value))+"::jsonb,9)")


def state():
    raw=f.sql("SELECT jsonb_build_object('value',value_json,'version',version) FROM app_settings WHERE key="+f.literal(KEY))
    return json.loads(raw) if raw else None


def core(db,mode,*args,gate="true",ttl="3600"):
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=gate,
             STORAGE_RESOURCE_CLEANUP_LOCK_TTL_SECONDS=ttl)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_cleanup_lock_core_test"),mode,*args],
                                              env=env,text=True,timeout=8))


def main():
    with ExitStack() as stack:
        root=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-lock-")))
        storage=root/"storage";storage.mkdir()
        db=init(root)
        env=dict(f.env_for(root,db),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
                 VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
        with patch.object(f,"env_for",return_value=env):
            rust=f.start(f.RUST,root,db)
        stack.callback(f.stop,rust)

        seed(None)
        assert core(db,"acquire",gate="false")["status"]==409 and state() is None
        active={"lock_owner":"other","lock_until":"9999-01-01T00:00:00Z","manual_progress":{"phase":"shared"}}
        seed(active);before=state()
        assert core(db,"acquire")["status"]==409 and state()==before
        assert request(rust[2])[0]==409 and state()==before
        assert core(db,"release","wrong")["status"]==200 and state()==before

        for value in [None, {}, {"lock_owner":"old","lock_until":"2000-01-01T00:00:00Z"},
                      {"lock_owner":"old","lock_until":"invalid"}, {"lock_owner":7,"lock_until":"9999-01-01T00:00:00Z"}]:
            seed(value)
            with ThreadPoolExecutor(max_workers=2) as pool:
                choices=list(pool.map(lambda _:core(db,"acquire"),range(2)))
            assert sorted(item["status"] for item in choices)==[200,409],choices
            winner=next(item for item in choices if item["status"]==200)
            assert re.fullmatch(r"rust:\d+:[0-9a-f-]{36}",winner["owner"]),winner
            assert request(rust[2])[0]==409
            earlier=state()["value"]["lock_until"]
            renewed=core(db,"renew",winner["owner"],"3600")
            assert renewed["status"]==200 and renewed["held"],renewed
            assert state()["value"]["lock_until"]>earlier
            assert core(db,"renew","wrong","3600")["status"]==409
            assert core(db,"release",winner["owner"])["status"]==200
            assert "lock_owner" not in state()["value"]
        seed(None)
        assert core(db,"double")["status"]==200 and "lock_owner" not in state()["value"]
        print("PASS Rust/C mutual exclusion, reentry and owner-only release",flush=True)

        for raw,expected in [("0",60),("-1",60),("+61",61),("7201",7200),(" 60",3600),("not-a-number",3600)]:
            seed({"manual_progress":{"phase":"done"},"opaque":[1,2]})
            result=core(db,"acquire",ttl=raw)
            assert result["status"]==200 and result["ttl"]==expected,result
            current=state()
            expiry=datetime.fromisoformat(current["value"]["lock_until"])
            remaining=(expiry-datetime.now(timezone.utc)).total_seconds()
            assert expected-3<remaining<=expected+1,(raw,remaining)
            f.sql("UPDATE app_settings SET value_json=jsonb_set(value_json,'{manual_progress,owner}',"+
                  "to_jsonb("+f.literal(result["owner"])+"::text)) WHERE key="+f.literal(KEY))
            status,progress=request(rust[2],"GET")
            assert status==200 and progress["active"] and "owner" not in progress,progress
            assert core(db,"release",result["owner"])["status"]==200
            current=state()["value"]
            assert current["opaque"]==[1,2] and "lock_owner" not in current
            assert request(rust[2],"GET")[1]["active"] is False
        print("PASS TTL bounds and progress compatibility",flush=True)

        seed(None)
        status,result=request(rust[2])
        assert status==200 and result["matched_tasks"]==0 and result["deleted_objects"]==0,result
        assert not list(storage.iterdir())
        print("PASS actual Rust cleanup with empty isolated storage",flush=True)


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
