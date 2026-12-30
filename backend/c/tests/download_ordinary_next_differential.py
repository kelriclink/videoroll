#!/usr/bin/env python3
"""Atomic next-ordinary admission (not a general Rust/C worker loop)."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import os
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f
from download_ordinary_claim_differential import BINARY, seed, signature

sql=f.sql

def setting(key, value):
    sql(f"INSERT INTO app_settings(key,value_json) VALUES({f.literal(key)},"
        f"{f.literal(json.dumps(value))}::jsonb) ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")

def next_claim(db):
    return json.loads(subprocess.check_output([str(BINARY),"claim-ordinary-next",db,"180"],
        env=dict(os.environ,VIDEOROLL_V2_DUBBING_BACKEND=""),
        text=True,timeout=20))

def prior(item, priority, size, available_at, created_at="2026-01-01"):
    sql(f"UPDATE tasks SET priority={priority},download_stage_total_bytes={size} WHERE id='{item[0]}';"
        f"UPDATE operation_inbox SET available_at={available_at},created_at='{created_at}' WHERE id='{item[2]}'")
    return item

def retire(item):
    sql(f"UPDATE operation_inbox SET status='failed',lease_token=NULL,lease_until=NULL WHERE id='{item[2]}'")

def settle(db, item, lease, kind="fail", reason=None):
    # Distinct fixture errors avoid tripping the unrelated repeated-error gate.
    reason=reason or f"fixture failure {item[2]}"
    return subprocess.run([str(BINARY),kind,db,*item,lease,"1",reason],
        capture_output=True,text=True,timeout=20)

def events(item):
    return int(sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{item[2]}' AND kind='job.claimed'"))

def wait_event(item):
    for _ in range(60):
        if events(item): return
        time.sleep(.1)
    raise AssertionError(f"no claim for {item}")

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-next-") as tmp:
        root=Path(tmp)
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        assert next_claim(db)=={"claimed":False}
        # Distinct Rust priority and bounded cost aging, then deterministic
        # creation order: huge priority 110 wins, then older capped large,
        # then two short ties by created_at, then unknown bytes (64s).
        high=prior(seed(),110,999999999999,"now()-interval '30 minutes'")
        older=prior(seed(),100,999999999999,"now()-interval '10 minutes'")
        short_a=prior(seed(),100,4194304,"'2026-02-01'","2026-01-01")
        short_b=prior(seed(),100,4194304,"'2026-02-01'","2026-01-02")
        # Give all rows comparable availability on a common fixed clock.
        sql(f"UPDATE operation_inbox SET available_at='2026-02-01' WHERE id IN ('{high[2]}','{short_a[2]}','{short_b[2]}');"
            f"UPDATE operation_inbox SET available_at='2026-02-01'::timestamptz-interval '10 minutes' WHERE id='{older[2]}'")
        unknown=prior(seed(),100,"NULL","'2026-02-01'")
        # High priority excluded rows must not win.
        blocked=[seed(cfg={"manual_download_only":True}),seed(cfg={"source_recovery":{}}),
                 seed(generation=1,workflow_generation=2),seed(task_state="canceled"),
                 seed(workflow_state="failed"),seed(stage="subtitle",workflow_stage="subtitle"),
                 seed(attempts=1)]
        for item in blocked: prior(item,200,1,"'2026-01-01'")
        future=seed(available="now()+interval '1 day'")
        setting("workflow.global_pause",{"paused":True})
        assert next_claim(db)=={"claimed":False}
        setting("workflow.global_pause",{"paused":False})
        env=dict(os.environ,VIDEOROLL_V2_DUBBING_BACKEND="index-echo")
        assert json.loads(subprocess.check_output([str(BINARY),"claim-ordinary-next",db,"180"],
                       env=env,text=True))=={"claimed":False}
        for item in [high,older,short_a,short_b,unknown]:
            receipt=next_claim(db)
            assert receipt.get("job_id")==item[2],(item,receipt,sql("SELECT value_json FROM app_settings WHERE key=\'workflow.global_pause\'"))
            assert signature(item)["previous_state"]=="pending"
            assert next_claim(db)=={"claimed":False}
            p=settle(db,item,receipt["lease_token"])
            assert p.returncode==0,p.stderr
            assert events(item)==1
        assert next_claim(db)=={"claimed":False}
        assert all(events(item)==0 for item in blocked+[future])
        for item in blocked+[future]: retire(item)

        # Retry fence: exact returned lease settles failure, future retry
        # is ignored until due; old token cannot settle the replacement.
        item=seed(max_attempts=2)
        first=next_claim(db)
        assert first["job_id"]==item[2]
        assert settle(db,item,first["lease_token"]).returncode==0
        assert next_claim(db)=={"claimed":False}
        sql(f"UPDATE operation_inbox SET available_at=now()-interval '1 second' WHERE id='{item[2]}'")
        second=next_claim(db)
        assert second["job_id"]==item[2] and second["attempts"]==2
        assert second["lease_token"]!=first["lease_token"]
        assert settle(db,item,first["lease_token"]).returncode!=0
        assert settle(db,item,second["lease_token"]).returncode==0
        assert events(item)==2

        # Expired running row and shared capacity with original Python inbox.
        expired=seed(state="running",attempts=1,max_attempts=2,until="now()-interval '1 minute'")
        legacy=str(uuid4())
        sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) VALUES('{legacy}','youtube-download:next-fixture','processing',now()+interval '1 minute')")
        assert next_claim(db)=={"claimed":False}
        sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id='{legacy}'")
        lease=next_claim(db)
        assert lease["job_id"]==expired[2] and lease["attempts"]==2
        assert signature(expired)["previous_state"]=="running" and signature(expired)["had_previous_lease"]
        assert settle(db,expired,lease["lease_token"]).returncode==0

        # Atomic competing C pollers: at most two live leases, no duplicates.
        setting("workflow.youtube_download_concurrency",{"max_concurrent":2})
        batch=[seed() for _ in range(4)]
        with ThreadPoolExecutor(max_workers=8) as ex:
            results=list(ex.map(lambda _:next_claim(db),range(8)))
        claimed=[r for r in results if r["claimed"]]
        # pg_try_advisory_xact_lock permits a skipped cycle; refill once.
        while len(claimed)<2:
            r=next_claim(db)
            assert r["claimed"],results
            claimed.append(r)
        assert len(claimed)==2 and len({r["job_id"] for r in claimed})==2
        assert next_claim(db)=={"claimed":False}
        assert sum(events(item) for item in batch)==2
        for item in batch: retire(item)

        # Real Rust scoped worker and C unscoped contender share the claim
        # fence. No external fetch: missing source URL fails original dispatch.
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        for round_index in range(3):
            setting("workflow.global_pause",{"paused":False})
            item=seed()
            rust=subprocess.Popen([str(f.RUST),"trial-worker","--task",item[0],"--workflow",item[1]],
                env=f.env_for(root,db),stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            try:
                # Exercise the Rust-wins path deterministically as well as
                # racing both claimants in the other two rounds.
                if round_index == 2:
                    wait_event(item)
                c=next_claim(db)
                wait_event(item)
                assert events(item)==1
                assert signature(item)["stage"]=="download"
                if c["claimed"]:
                    assert c["job_id"]==item[2]
                    rust.terminate()
                    rust.wait(timeout=10)
                    assert settle(db,item,c["lease_token"]).returncode==0
                else:
                    # trial_worker returns a conflict for a failed workflow.
                    # Verify the actual dispatch error, not just a nonzero exit.
                    assert rust.wait(timeout=15)==1
                    assert sql(f"""SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
                        WHERE j.id='{item[2]}' AND j.state='failed' AND w.state='failed'
                        AND j.last_error LIKE '%missing YouTube source%' AND j.attempts=1
                        AND j.lease_token IS NULL AND j.lease_until IS NULL""")=="1"
                assert events(item)==1
                assert next_claim(db)=={"claimed":False}
                assert sql(f"SELECT count(*) FROM assets WHERE task_id='{item[0]}'")=="0"
                assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{item[1]}' AND stage='subtitle'")=="0"
            finally:
                if rust.poll() is None:
                    rust.kill();rust.wait()
        print("PASS next ordinary selection: priority/size/age/tie order, excluded work, pause/Echo/empty, shared cap, retries, expired claim, competing C and actual Rust")
if __name__=="__main__":
    try: main()
    finally:
        if f.created: subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
