#!/usr/bin/env python3
"""Test-only one-shot composition on disposable DB + preexisting synthetic receipts."""
import json
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlparse

import source_recovery_differential as f
import native_subtitle_reuse_differential as reuse
import native_subtitle_snapshot_differential as snapshot
import native_subtitle_failure_differential as failure
import native_subtitle_defer_differential as defer
import native_subtitle_trace_differential as trace
from native_subtitle_lease_differential import BINARY, seed, sql, setting, GUARD, release

def mark(x,mode):
    sql(f"UPDATE vr2_workflows SET configuration=configuration||jsonb_build_object('native_subtitle_fixture_v1','{mode}') WHERE id='{x[1]}'")
def tick(db,root,x,mode,*,prior="-",key="-",marker="SYNTHETIC_SUBTITLE_FIXTURE_V1"):
    env=dict(f.env_for(root,db),VIDEOROLL_V2_DUBBING_BACKEND="")
    return subprocess.run([str(BINARY),"fixture-tick",db,*x[:2],str(root),marker,mode,prior,key],
                          env=env,text=True,capture_output=True,timeout=40)
def checked(p,claimed=True):
    assert p.returncode==0,(p.stdout,p.stderr)
    assert json.loads(p.stdout)=={"claimed":claimed,"settled":claimed}
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-tick-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD);subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",VIDEOROLL_V2_ASR_ENDPOINT="http://127.0.0.1:1/audio/transcriptions")
        setting("subtitle.auto_profile",{"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]})
        # Test seam only: emulate existing exact legacy mirror startup for
        # the C case, never new request synthesis/log writes or provider IO.
        # Rust performs the original stage startup against the fixture.
        sql("""CREATE FUNCTION fixture_tick_arm() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.kind='job.claimed' THEN
          UPDATE subtitle_jobs s SET status='running',lease_owner=j.lease_token::text,lease_until=j.lease_until,
            heartbeat_at=now(),error_message=NULL FROM vr2_jobs j
            WHERE s.id=j.id AND j.id=NEW.job_id AND s.operation_key=j.operation_key
              AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.configuration->>'fixture_tick_side'='C'
                      AND w.configuration->>'native_subtitle_fixture_v1' IN ('snapshot','historical'));
          UPDATE translation_agent_runs SET lease_owner=NEW.details->>'lease_token'
            WHERE lease_owner='arm' AND task_id=(SELECT task_id FROM vr2_jobs WHERE id=NEW.job_id);
          IF EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=NEW.workflow_id AND w.configuration->>'native_subtitle_fixture_v1'='pause') THEN
            UPDATE app_settings SET value_json='{"paused":true}' WHERE key='workflow.global_pause';
          END IF;
        END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_tick_arm AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_tick_arm()""")
        # Both sides use the same configuration except transient test-only
        # mirror seam flag. Normalize only this explicit fixture metadata.
        for mode,make in (("historical",reuse.fixture),("snapshot",lambda p:snapshot.fixture(p,True))):
            setting("workflow.global_pause",{"paused":False})
            r,c=make(root),make(root)
            for x in (r,c):mark(x["ids"],mode)
            sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"fixture_tick_side\":\"C\"}}' WHERE id='{c['ids'][1]}'")
            rt,ct=trace.fixture(r["ids"]),trace.fixture(c["ids"])
            rp={k:trace.state(v) for k,v in rt.items()};cp={k:trace.state(v) for k,v in ct.items()}
            rr=reuse.rust_run(env,r)
            rtok=sql(f"SELECT details->>'lease_token' FROM workflow_events WHERE job_id='{r['ids'][2]}' AND kind='job.claimed'")
            setting("workflow.global_pause",{"paused":False})
            opts=dict(prior=c.get("prior","-"),key=c["key"])
            checked(tick(db,root,c["ids"],mode,**opts))
            ctok=sql(f"SELECT details->>'lease_token' FROM workflow_events WHERE job_id='{c['ids'][2]}' AND kind='job.claimed'")
            cc=reuse.snap(c);cc["flow"][2].pop("fixture_tick_side")
            assert cc==rr,(mode,rr,cc)
            assert trace.prove(rt,rp,rtok)==trace.prove(ct,cp,ctok)
            before=snapshot.exact(c) if mode=="snapshot" else reuse.exact(c)
            checked(tick(db,root,c["ids"],mode,**opts),False)
            assert (snapshot.exact(c) if mode=="snapshot" else reuse.exact(c))==before
        print("PASS guarded Rust/C one-shot historical/current snapshot, same native claim + receipt + Render + trace and replay",flush=True)
        setting("workflow.global_pause",{"paused":False})
        r,c=seed(max_attempts=1),seed(max_attempts=1)
        for x in (r,c):mark(x,"missing-raw");failure.setup(x)
        rr=failure.wait_for_failure(env,r)
        setting("workflow.global_pause",{"paused":False})
        checked(tick(db,root,c,"missing-raw"))
        assert failure.snap(c)==rr
        # Original immediate pause during slow raw lookup. No media emitted.
        setting("workflow.global_pause",{"paused":False})
        r,c=defer.fixture(attempts=1,max_attempts=2),defer.fixture(attempts=1,max_attempts=2)
        for x in (r,c):mark(x,"pause")
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{r[0]}','video_raw','fixture-not-a-real-file')")
        sql("""ALTER TABLE assets RENAME TO fixture_assets;
        CREATE FUNCTION fixture_slow_raw_key(text) RETURNS text LANGUAGE plpgsql STABLE AS $$
          BEGIN IF current_query() LIKE 'SELECT storage_key FROM assets%' THEN
            PERFORM pg_sleep(3); RAISE EXCEPTION 'fixture stops before raw media access'; END IF; RETURN $1; END $$;
        CREATE VIEW assets AS SELECT id,task_id,kind,fixture_slow_raw_key(storage_key) AS storage_key,
                   sha256,size_bytes,duration_ms,created_at FROM fixture_assets""")
        try:rr=defer.rust_run(env,r,0)
        finally:sql("DROP VIEW assets; DROP FUNCTION fixture_slow_raw_key(text); ALTER TABLE fixture_assets RENAME TO assets")
        setting("workflow.global_pause",{"paused":False})
        checked(tick(db,root,c,"pause"))
        assert defer.check(c,0,initial_attempts=1)==rr
        print("PASS guarded missing-raw failure and claim-trigger cooperative pause/refund",flush=True)
        setting("workflow.global_pause",{"paused":False})
        x=seed(max_attempts=1);failure.setup(x)
        before=failure.snapshot_exact(x)
        assert tick(db,root,x,"missing-raw").returncode!=0
        assert failure.snapshot_exact(x)==before
        mark(x,"missing-raw");before=failure.snapshot_exact(x)
        assert tick(db,root,x,"missing-raw",marker="wrong").returncode!=0
        assert failure.snapshot_exact(x)==before
        setting("workflow.global_pause",{"paused":True})
        before=failure.snapshot_exact(x)
        checked(tick(db,root,x,"missing-raw"),False)
        assert failure.snapshot_exact(x)==before
        setting("workflow.global_pause",{"paused":False})
        with ThreadPoolExecutor(max_workers=4) as pool:ps=list(pool.map(lambda _:tick(db,root,x,"missing-raw"),range(4)))
        for p in ps:assert p.returncode==0,(p.stdout,p.stderr)
        assert sum(json.loads(p.stdout)["settled"] for p in ps)==1
        assert failure.snap(x)["job"]["attempts"]==1
        # Stale claim loses workflow ownership before first heartbeat. Trace
        # still interrupted for only the claimed token; no terminal event.
        setting("workflow.global_pause",{"paused":False})
        x=seed(max_attempts=1);mark(x,"missing-raw");failure.setup(x)
        tx=trace.fixture(x);prior={k:trace.state(v) for k,v in tx.items()}
        sql(f"""CREATE FUNCTION fixture_tick_cancel() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.kind='job.claimed' AND NEW.job_id='{x[2]}' THEN
            UPDATE vr2_workflows SET state='canceled' WHERE id=NEW.workflow_id;
          END IF; RETURN NEW; END $$;
          CREATE TRIGGER zz_fixture_tick_cancel AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_tick_cancel()""")
        try:
            p=tick(db,root,x,"missing-raw")
            assert p.returncode!=0 and "worker lease lost" in p.stderr,p.stderr
            token=sql(f"SELECT details->>'lease_token' FROM workflow_events WHERE job_id='{x[2]}' AND kind='job.claimed'")
            trace.prove(tx,prior,token)
            assert sql(f"SELECT state FROM vr2_jobs WHERE id='{x[2]}'")=="running"
            assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{x[2]}' AND kind<>'job.claimed'")=="0"
        finally:sql("DROP TRIGGER zz_fixture_tick_cancel ON workflow_events; DROP FUNCTION fixture_tick_cancel()")
        # Refuse falsely labelled missing-raw before claim.
        y=seed(max_attempts=1);mark(y,"missing-raw");failure.setup(y)
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{y[0]}','video_raw','synthetic-raw-ledger')")
        before=failure.snapshot_exact(y)
        assert tick(db,root,y,"missing-raw").returncode!=0 and failure.snapshot_exact(y)==before
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS missing marker/mode/global pause no-claim and concurrent once-only settlement",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
