#!/usr/bin/env python3
"""Native subtitle scoped claim/heartbeat. Real guarded Rust trial fails before media."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from download_ordinary_claim_differential import seed as base_seed,sql,signature,release
from download_ordinary_next_differential import setting
from worker_exhausted_differential import GUARD

BINARY=Path(os.environ.get("VIDEOROLL_NATIVE_SUBTITLE_LEASE_TEST",f.ROOT/"backend/c/.deps/cmake-debug/vr_native_subtitle_lease_test"))
CFG={"auto_publish":False,"auto_dub_p2":False,"selective_retranslate":True}
def seed(**kw):
    kw.setdefault("cfg",CFG);kw.setdefault("source","local")
    kw.setdefault("stage","subtitle");kw.setdefault("workflow_stage","subtitle")
    return base_seed(**kw)
def row(x):
    return sql(f"SELECT to_jsonb(j)::text FROM vr2_jobs j WHERE id='{x[2]}'")
def claim(db,x,slots="3",backend=""):
    env=dict(f.env_for(Path("/tmp"),db),VIDEOROLL_V2_SUBTITLE_SLOTS=slots,VIDEOROLL_V2_DUBBING_BACKEND=backend)
    return json.loads(subprocess.check_output([str(BINARY),"claim",db,*x[:2],"180"],env=env,text=True,timeout=20))
def heartbeat(db,x,token):
    return json.loads(subprocess.check_output([str(BINARY),"heartbeat",db,x[2],token,"180"],text=True,timeout=20))["held"]
def mirror(x,token,op=None,status="running"):
    sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)"
        f" VALUES('{x[2]}','{x[0]}','{status}','{op or 'ordinary-test:'+x[2]}','{token}',now()-interval '1 minute',NULL)")
def mirror_state(x):
    return sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{x[2]}'")
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-lease-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),
                 GUARD_LOG=str(glog),VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_SUBTITLE_SLOTS="3",
                 VIDEOROLL_V2_REMOTE_RENDER="false")
        # Trigger simulates an already-installed legacy mirror owned by the
        # exact newly claimed token, purely for heartbeat observation.
        sql("""CREATE FUNCTION fixture_mirror_claim() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.kind='job.claimed' AND NEW.details->>'stage'='subtitle' THEN
            UPDATE subtitle_jobs SET lease_owner=NEW.details->>'lease_token' WHERE id=NEW.job_id;
          END IF; RETURN NEW; END $$;
          CREATE TRIGGER fixture_mirror_claim AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_mirror_claim()""")
        try:
            for kw in ({},{"state":"running","attempts":1,"max_attempts":2,"until":"now()-interval '30 seconds'"},
                       {"state":"running","attempts":1,"max_attempts":2,"until":"NULL"}):
                setting("workflow.global_pause",{"paused":False})
                r,c=seed(**kw),seed(**kw)
                mirror(r,str(uuid4()));mirror(c,str(uuid4()))
                proc=subprocess.run([str(f.RUST),"trial-worker","--task",r[0],"--workflow",r[1]],
                    env=env,capture_output=True,text=True,timeout=30)
                assert proc.returncode!=0,proc.stdout
                assert sql(f"SELECT state FROM vr2_jobs WHERE id='{r[2]}'")=="failed",(proc.stderr,proc.stdout)
                assert "raw video is missing for transcription" in sql(f"SELECT last_error FROM vr2_jobs WHERE id='{r[2]}'")
                got=claim(db,c);assert got["claimed"] and got["job_id"]==c[2],got
                assert signature(r)==signature(c),(signature(r),signature(c))
                assert claim(db,c)=={"claimed":False}
                assert heartbeat(db,c,got["lease_token"].upper())
                assert sql(f"SELECT s.lease_until=j.lease_until AND s.heartbeat_at IS NOT NULL FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE s.id='{c[2]}'")=="t"
                release(c)
                assert not heartbeat(db,c,got["lease_token"])
            # Missing-raw fast failure can race the immediate heartbeat.
            # Delay only the original raw-key SELECT in a synthetic view,
            # then raise locally before any file read or model invocation.
            setting("workflow.global_pause",{"paused":False})
            r=seed();mirror(r,str(uuid4()))
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{r[0]}','video_raw','fixture-not-a-real-file')")
            sql("""ALTER TABLE assets RENAME TO fixture_assets;
              CREATE FUNCTION fixture_slow_raw_key(text) RETURNS text LANGUAGE plpgsql STABLE AS $$
              BEGIN IF current_query() LIKE 'SELECT storage_key FROM assets%' THEN
                PERFORM pg_sleep(2); RAISE EXCEPTION 'fixture stops before raw media access';
              END IF; RETURN $1; END $$;
              CREATE VIEW assets AS SELECT id,task_id,kind,fixture_slow_raw_key(storage_key) AS storage_key,
                sha256,size_bytes,duration_ms,created_at FROM fixture_assets""")
            try:
                proc=subprocess.run([str(f.RUST),"trial-worker","--task",r[0],"--workflow",r[1]],
                    env=env,capture_output=True,text=True,timeout=30)
                assert proc.returncode!=0
                assert sql(f"SELECT state FROM vr2_jobs WHERE id='{r[2]}'")=="failed",(proc.stdout,proc.stderr)
                assert sql(f"SELECT heartbeat_at IS NOT NULL FROM subtitle_jobs WHERE id='{r[2]}'")=="t"
            finally:sql("DROP VIEW assets; DROP FUNCTION fixture_slow_raw_key(text); ALTER TABLE fixture_assets RENAME TO assets")
            assert glog.exists() and "allow-pg" in glog.read_text()
            assert "deny-" not in glog.read_text(),glog.read_text()
        finally:sql("DROP TRIGGER fixture_mirror_claim ON workflow_events; DROP FUNCTION fixture_mirror_claim()")
        print("PASS real scoped Rust trial claims and mirror heartbeat before safe missing-raw failure, pending/expired/null leases",flush=True)
        for kw in ({"available":"now()+interval '1 hour'"},{"state":"running","until":"now()+interval '1 hour'"},
            {"generation":1,"workflow_generation":2},{"task_state":"canceled"},{"owner":"python"},
            {"workflow_state":"paused"},{"workflow_state":"failed"},{"workflow_stage":"render"},
            {"attempts":1},{"stage":"dubbing"},{"cfg":{**CFG,"parallel_youdub":True}},
            {"cfg":{**CFG,"parallel_echo":True}}):
            x=seed(**kw);before=row(x)
            assert claim(db,x)=={"claimed":False},kw
            assert row(x)==before and signature(x) is None
            release(x)
        x=seed();other=seed();before=row(x)
        assert claim(db,(x[0],other[1],x[2]))=={"claimed":False}
        assert row(x)==before and signature(x) is None
        setting("workflow.global_pause",{"paused":True})
        assert claim(db,x)=={"claimed":False};assert row(x)==before
        setting("workflow.global_pause",{"paused":False})
        assert claim(db,x,backend="index-echo")=={"claimed":False};assert row(x)==before
        # Match global capacity across scoped claims; active stale/canceled/
        # foreign-owner peers do not occupy the native subtitle slot.
        with ThreadPoolExecutor(max_workers=2) as p:
            results=list(p.map(lambda v:claim(db,v,slots="1"),(x,other)))
        assert sum(r["claimed"] for r in results)==1,results
        winner=(x,other)[0 if results[0]["claimed"] else 1];loser=other if winner==x else x
        token=next(r["lease_token"] for r in results if r["claimed"])
        assert claim(db,loser,slots="1")=={"claimed":False}
        assert not heartbeat(db,winner,str(uuid4()))
        release(winner)
        got=claim(db,loser,slots="1");assert got["claimed"];release(loser)
        assert not heartbeat(db,winner,token)
        for kw in ({"owner":"python"},{"task_state":"canceled"},{"workflow_state":"paused"},
                   {"generation":1,"workflow_generation":2},{"workflow_stage":"render"}):
            peer=seed(state="running",until="now()+interval '1 hour'",**kw)
            x=seed();assert claim(db,x,slots="1")["claimed"],kw;release(x);release(peer)
        # Real Rust same-stage admission counts a lease claimed by C.
        occupied,waiting=seed(),seed()
        assert claim(db,occupied,slots="1")["claimed"]
        setting("workflow.global_pause",{"paused":False})
        proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",waiting[0],"--workflow",waiting[1]],
            env=dict(env,VIDEOROLL_V2_SUBTITLE_SLOTS="1"),stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        try:
            time.sleep(4)
            assert proc.poll() is None and signature(waiting) is None
            release(occupied)
            out,err=proc.communicate(timeout=20)
            assert proc.returncode!=0 and signature(waiting) is not None,(out,err)
            assert "raw video is missing for transcription" in sql(f"SELECT last_error FROM vr2_jobs WHERE id='{waiting[2]}'")
        finally:
            if proc.poll() is None:proc.kill();proc.communicate(timeout=5)
        assert "deny-" not in glog.read_text()
        setting("workflow.global_pause",{"paused":False})
        print("PASS scoped no cross-task, global pause, mixed defer, real Rust competing C lease, capacity/concurrency, live/expired/generation and owner fences",flush=True)
        # Mirror must match operation key, token and running status, while a
        # primary renewal can succeed without any mirror.
        for field in ("match","operation","owner","status","missing","pause","cancel","expiry","generation"):
            x=seed(max_attempts=2);got=claim(db,x);assert got["claimed"];token=got["lease_token"]
            if field!="missing":mirror(x,str(uuid4()) if field=="owner" else token,
                op="foreign:"+x[2] if field=="operation" else None,status="queued" if field=="status" else "running")
            if field=="pause":sql(f"UPDATE vr2_workflows SET state='paused' WHERE id='{x[1]}'")
            if field=="cancel":sql(f"UPDATE tasks SET status='canceled' WHERE id='{x[0]}'")
            if field=="generation":sql(f"UPDATE vr2_workflows SET generation=2 WHERE id='{x[1]}'")
            if field=="expiry":release(x)
            before=row(x);legacy=mirror_state(x)
            held=heartbeat(db,x,token)
            if field in ("pause","cancel","expiry","generation"):
                assert not held and row(x)==before and mirror_state(x)==legacy,field
            else:
                assert held
                if field=="match":assert sql(f"SELECT s.lease_until=j.lease_until FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE s.id='{x[2]}'")=="t"
                else:assert mirror_state(x)==legacy,field
            release(x)
        # Global pause is checked independently by the original worker loop,
        # not by the heartbeat. A primary lease renewal remains committed if
        # the second (legacy mirror) statement is rejected.
        x=seed();got=claim(db,x);token=got["lease_token"];mirror(x,token)
        setting("workflow.global_pause",{"paused":True})
        assert heartbeat(db,x,token)
        setting("workflow.global_pause",{"paused":False})
        old=mirror_state(x)
        sql(f"UPDATE vr2_jobs SET lease_until=now()+interval '30 seconds' WHERE id='{x[2]}'")
        sql(f"""CREATE FUNCTION reject_subtitle_mirror() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.id='{x[2]}' THEN RAISE EXCEPTION 'fixture mirror reject'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER reject_subtitle_mirror BEFORE UPDATE ON subtitle_jobs FOR EACH ROW EXECUTE FUNCTION reject_subtitle_mirror()""")
        try:
            proc=subprocess.run([str(BINARY),"heartbeat",db,x[2],token,"180"],capture_output=True,text=True,timeout=20)
            assert proc.returncode!=0 and mirror_state(x)==old
            assert sql(f"SELECT lease_until>now()+interval '120 seconds' FROM vr2_jobs WHERE id='{x[2]}'")=="t"
        finally:sql("DROP TRIGGER reject_subtitle_mirror ON subtitle_jobs; DROP FUNCTION reject_subtitle_mirror()")
        release(x)
        # Atomic claim and audit event rollback on a trigger failure.
        x=seed();before=row(x)
        sql(f"""CREATE FUNCTION fixture_reject_claim() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.job_id='{x[2]}' AND NEW.kind='job.claimed' THEN RAISE EXCEPTION 'fixture reject'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_reject_claim BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_reject_claim()""")
        try:
            proc=subprocess.run([str(BINARY),"claim",db,*x[:2],"180"],capture_output=True,text=True,timeout=20)
            assert proc.returncode!=0 and row(x)==before and signature(x) is None
        finally:sql("DROP TRIGGER fixture_reject_claim ON workflow_events; DROP FUNCTION fixture_reject_claim()")
        assert claim(db,x)["claimed"]
        print("PASS exact mirror fencing and claim/event rollback; no C stage execution or settlement",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
