#!/usr/bin/env python3
"""Original trace interruption, exact per-attempt ownership, no trace/model execution."""
import json
from pathlib import Path
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY,seed,claim,sql,release,setting,GUARD
from native_subtitle_failure_differential import fail,wait_for_failure,snapshot_exact

STAMP="2026-01-01 00:00:00+00"
def trace(x,label,*,owner="arm",status="running",kind="subtitle_translation_thinking",
          native_job=None,checkpoint_lease="old-checkpoint",task=None):
    ident,event=map(str,(uuid4(),uuid4()))
    value={"native_job_id":native_job or x[2],"native_lease":checkpoint_lease,"operation":"synthetic"}
    t=task or x[0]
    sql(f"""INSERT INTO translation_agent_runs(id,agent_type,status,task_id,term,query,checkpoint,checkpoint_version,
      steps,result,error,lease_owner,lease_until,started_at,created_at,updated_at,finished_at)
      VALUES('{ident}','{kind}','{status}','{t}','{label}','fixture synthetic', '{json.dumps(value)}',3,
      '[{{"synthetic":true}}]','{{"checkpoint":"keep"}}','old error','{owner}','{STAMP}','{STAMP}','{STAMP}','{STAMP}',
      {"NULL" if status=="running" else "'"+STAMP+"'"});
      INSERT INTO translation_agent_events(id,run_id,kind,action,status,event,created_at)
      VALUES('{event}','{ident}','llm','fixture','running','{{"fixture":true}}','{STAMP}')""")
    return ident
def state(ident):
    return json.loads(sql(f"""SELECT jsonb_build_object('run',to_jsonb(r),'events',
     (SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_agent_events e WHERE run_id=r.id))
     FROM translation_agent_runs r WHERE id='{ident}'"""))
def interrupt(db,x,token):
    return subprocess.run([str(BINARY),"interrupt-trace",db,x[0],x[2],token],text=True,capture_output=True,timeout=20)
def fixture(x):
    labels={}
    labels["matching-a"]=trace(x,"matching-a")
    labels["matching-b"]=trace(x,"matching-b",checkpoint_lease="intentionally-different")
    labels["new-owner"]=trace(x,"new-owner",owner=str(uuid4()))
    labels["finished"]=trace(x,"finished",status="succeeded")
    labels["other-type"]=trace(x,"other-type",kind="rag_term_research")
    labels["other-job"]=trace(x,"other-job",native_job=str(uuid4()))
    return labels
def prove(traces,previous,token):
    summary={}
    for label,ident in traces.items():
        stored=state(ident);old=previous[label]
        expected=old["run"].copy()
        if expected["lease_owner"]=="arm":expected["lease_owner"]=token
        if label in ("matching-a","matching-b"):
            assert stored["run"]["finished_at"] is not None and stored["run"]["updated_at"]!=expected["updated_at"]
            expected.update(status="interrupted",error="worker interrupted",
                            finished_at=stored["run"]["finished_at"],updated_at=stored["run"]["updated_at"])
        assert stored["run"]==expected,(label,expected,stored)
        assert stored["events"]==old["events"],label
        summary[label]=(stored["run"]["status"],stored["run"]["error"],
                        stored["run"]["finished_at"] is not None,stored["run"]["updated_at"]!=old["run"]["updated_at"])
    return summary
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-trace-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false")
        setting("workflow.global_pause",{"paused":False})
        r,c=seed(),seed();rt,ct=fixture(r),fixture(c)
        prev_r={k:state(v) for k,v in rt.items()};prev_c={k:state(v) for k,v in ct.items()}
        # Mimic prior trace rows belonging to only the actual claimed token.
        # No fake model calls or trace-start state are executed.
        sql("""CREATE FUNCTION fixture_arm_trace() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.kind='job.claimed' THEN
          UPDATE translation_agent_runs SET lease_owner=NEW.details->>'lease_token'
          WHERE lease_owner='arm' AND task_id=(SELECT task_id FROM vr2_jobs WHERE id=NEW.job_id);
        END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_arm_trace AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_arm_trace()""")
        try:
            rr=wait_for_failure(env,r)
            assert "raw video is missing for transcription" in rr["job"]["error"]
            token_r=sql(f"SELECT details->>'lease_token' FROM workflow_events WHERE job_id='{r[2]}' AND kind='job.claimed'")
            token_c=claim(db,c)["lease_token"]
            # Claim event trigger assigned C token; interrupt old attempt's
            # rows even after native expiry/replacement, as Rust does.
            # First compare exact actual active-worker interruption.
            p=interrupt(db,c,token_c.upper());assert p.returncode==0 and p.stdout.strip()=="2",p.stderr
            assert prove(rt,prev_r,token_r)==prove(ct,prev_c,token_c)
            assert interrupt(db,c,token_c).stdout.strip()=="0"
            assert fail(db,c,token_c,rr["job"]["error"]).returncode==0
            assert rr==__import__("native_subtitle_failure_differential").snap(c)
            print("PASS real Rust/C pre-settlement interruption, sibling own token, legacy checkpoint mismatch, terminal/type/job/owner fences, exact history/events preserved",flush=True)
            # When telemetry UPDATE fails, original worker still settles.
            setting("workflow.global_pause",{"paused":False})
            r,c=seed(),seed();ri=trace(r,"reject-trace");ci=trace(c,"reject-trace")
            sql(f"""CREATE FUNCTION fixture_reject_trace() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.id IN ('{ri}','{ci}') AND NEW.status='interrupted' THEN RAISE EXCEPTION 'fixture telemetry failure'; END IF; RETURN NEW; END $$;
            CREATE TRIGGER fixture_reject_trace BEFORE UPDATE ON translation_agent_runs FOR EACH ROW EXECUTE FUNCTION fixture_reject_trace()""")
            try:
                rr=wait_for_failure(env,r)
                assert state(ri)["run"]["status"]=="running" and rr["job"]["state"]=="failed"
                token=claim(db,c)["lease_token"];old=state(ci)
                p=interrupt(db,c,token);assert p.returncode!=0 and state(ci)==old
                assert fail(db,c,token,rr["job"]["error"]).returncode==0
                assert state(ci)==old and rr==__import__("native_subtitle_failure_differential").snap(c)
            finally:sql("DROP TRIGGER fixture_reject_trace ON translation_agent_runs; DROP FUNCTION fixture_reject_trace()")
        finally:sql("DROP TRIGGER fixture_arm_trace ON workflow_events; DROP FUNCTION fixture_arm_trace()")
        assert "deny-" not in glog.read_text()
        print("PASS actual original fail-soft telemetry failure and separate C scheduler settlement",flush=True)
        # A worker with an expired/superseded lease is permitted to close only
        # its own stale traces, but cannot mutate the successor or foreign Task.
        setting("workflow.global_pause",{"paused":False})
        x=seed(max_attempts=2);token=claim(db,x)["lease_token"]
        old1=trace(x,"old1",owner=token);old2=trace(x,"old2",owner=token)
        foreign=trace(x,"foreign",owner=token,task=str(uuid4()))
        pre_foreign=state(foreign)
        release(x);new=claim(db,x)["lease_token"];assert new!=token
        live=trace(x,"next lease",owner=new);pre_live=state(live)
        before=snapshot_exact(x)
        with ThreadPoolExecutor(max_workers=4) as pool:vals=list(pool.map(lambda _:interrupt(db,x,token),range(4)))
        assert all(p.returncode==0 for p in vals) and sum(int(p.stdout.strip()) for p in vals)==2
        assert all(state(i)["run"]["status"]=="interrupted" for i in (old1,old2))
        assert state(live)==pre_live and state(foreign)==pre_foreign
        assert snapshot_exact(x)==before
        print("PASS stale token own-row cleanup, successor and inconsistent foreign task untouched; concurrent idempotent no job/event/circuit mutation",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
