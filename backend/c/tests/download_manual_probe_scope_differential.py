#!/usr/bin/env python3
"""Existing manual-enqueued raw scope drift during actual C fake probe.

Only the existing B64 C worker command against synthetic raw marker bytes,
exact fake ffprobe argv, Unix-only owned PostgreSQL, no downloader or media.
Conservative C holds are not Rust behavioral equality claims.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import tempfile
import time
from uuid import uuid4

import download_manual_enqueued_reuse_differential as m

def sql(q):return m.sql(q)

def wait_marker(path):
    deadline=time.monotonic()+15
    while time.monotonic()<deadline:
        if path.is_file():return path.read_text()
        time.sleep(.05)
    raise AssertionError("owned fake probe did not reach fixture marker")

def starttime(pid):
    try:text=Path(f"/proc/{pid}/stat").read_text()
    except FileNotFoundError:return None
    return text.rsplit(")",1)[1].split()[19]

def mutated(root,db,case):
    e=m.seed(root)
    t,w,j,a,key=e
    started=root/(t+".started")
    finished=root/(t+".finished")
    token=str(uuid4())
    expect_stale=case in ("generation","token")
    with ThreadPoolExecutor(max_workers=1) as pool:
        work=pool.submit(m.run,root,db,e,mode="hold",probe_count=1,
            extra={"PROBE_STARTED":str(started),"PROBE_FINISHED":str(finished)},
            expected_rc=1 if expect_stale else 0)
        pid_text,owned_start=wait_marker(started).split()
        pid=int(pid_text);assert pid>1 and starttime(pid)==owned_start
        if case=="flags":
            sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"manual_download_enqueued\":false}}'::jsonb WHERE id='{w}'")
        elif case=="url":
            sql(f"UPDATE tasks SET source_url='https://youtu.be/abcdefghijk' WHERE id='{t}'")
        elif case=="asset":
            sql(f"UPDATE assets SET sha256=repeat('0',64) WHERE id='{a}'")
        elif case=="legacy":
            sql(f"INSERT INTO operation_inbox(id,operation_key,status,request_json) VALUES(gen_random_uuid(),'youtube-download:{t}','pending','{{}}')")
        elif case=="generation":
            # Both generations drift together: generic heartbeat alone would
            # still accept the matching cursor/token. Scope binds original gen.
            sql(f"UPDATE vr2_workflows SET generation=2 WHERE id='{w}'; UPDATE operation_inbox SET generation=2 WHERE id='{j}'")
        elif case=="token":
            sql(f"UPDATE operation_inbox SET lease_token='{token}' WHERE id='{j}'")
        elif case=="pause":
            sql("""INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{"paused":true}')
              ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")
        else:raise AssertionError("unknown fixture")
        work.result(timeout=40)
    assert not finished.exists(),"scope-drift probe completed despite guard"
    assert starttime(pid)!=owned_start,"owned fake probe still alive or unreaped"
    r=m.projection(e)
    assert r["flow"][:2]==["running","download"] and r["other_jobs"]==0
    assert r["asset"][3] is None and r["asset_count"]==1 and r["object"] is None and r["refs"]==0
    assert not any(pair[0] in ("job.succeeded","workflow.succeeded") for pair in r["outcomes"])
    assert (root/key).read_bytes()==m.BYTES
    assert len(r["claims"])==1
    if expect_stale:
        assert r["job"]["state"]=="running" and not r["job"]["lease_cleared"] and r["job"]["attempts"]==1
        if case=="token":
            assert sql(f"SELECT lease_token::text FROM operation_inbox WHERE id='{j}'")==token
        else:
            assert sql(f"SELECT generation::text FROM operation_inbox WHERE id='{j}'")=="2"
    elif case=="pause":
        assert r["job"]["state"]=="pending" and r["job"]["attempts"]==0 and r["job"]["lease_cleared"]
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    elif case=="asset":
        # Third same fingerprint across distinct fixture tasks: the existing
        # Worker circuit breaker auto-pauses and refunds this owned attempt.
        message="conflict: manual enqueued raw proof changed after claim"
        assert r["job"]["state"]=="pending" and r["job"]["attempts"]==0 and r["job"]["lease_cleared"]
        assert r["job"]["error"]==message
        assert r["outcomes"]==[["job.failed_attempt",{"stage":"download","attempts":1,
            "state":"pending","auto_paused":True,"error":message}]]
        pause=json.loads(sql("SELECT value_json::text FROM app_settings WHERE key='workflow.global_pause'"))
        triggered=pause.get("triggered_at")
        assert type(triggered) is int and 0<=int(sql("SELECT extract(epoch FROM clock_timestamp())::bigint"))-triggered<=30
        assert pause=={"paused":True,"source":"repeated_error","stage":"download",
            "count":3,"window_seconds":300,"triggered_at":triggered}
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    else:
        assert r["job"]["state"]=="pending" and r["job"]["attempts"]==1 and r["job"]["lease_cleared"]
        assert r["job"]["error"]=="conflict: manual enqueued raw proof changed after claim"
    # Prevent an unrelated next fixture from observing this synthetic active
    # or pending attempt as a capacity consumer; scoped exact fixture ID only.
    sql(f"UPDATE vr2_workflows SET state='failed' WHERE id='{w}'")
    print("PASS local manual probe scope drift",case,"no finish/success, child reaped",flush=True)

def main():
    if not __debug__:raise RuntimeError("fixture requires assertions enabled")
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    m.check_netns();m.binary_fence()
    with tempfile.TemporaryDirectory(prefix="vr-manual-probe-scope-") as tmp:
        root=Path(tmp);pg=m.PrivatePG(root)
        try:
            db=pg.init();m.f.sql=pg.sql
            assert m.PROBE.count("    time.sleep(8)")==1
            probe_text=m.PROBE.replace("    time.sleep(8)", """    marker=pathlib.Path(os.environ['PROBE_STARTED'])
    pending=marker.with_suffix('.pending')
    start=pathlib.Path('/proc/self/stat').read_text().rsplit(')',1)[1].split()[19]
    pending.write_text(str(os.getpid())+' '+start)
    pending.replace(marker)
    time.sleep(12)
    pathlib.Path(os.environ['PROBE_FINISHED']).touch()""")
            probe=root/"fake-ffprobe";probe.write_text(probe_text);probe.chmod(0o700)
            for case in ("flags","url","asset","legacy","generation","token","pause"):
                mutated(root,db,case)
            print("PASS local manual scope 7 mid-probe drift/guard cases; no transfer",flush=True)
        finally:
            try:pg.cleanup()
            finally:m.binary_fence()

if __name__=="__main__":main()
