#!/usr/bin/env python3
"""Guarded original worker vs explicit C DB-only maintenance; disposable PG."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import subprocess
import tempfile
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from download_ordinary_claim_differential import seed, sql, lit
from download_ordinary_next_differential import setting
from download_ordinary_reuse_differential import wait, stop
from native_subtitle_trace_differential import trace, state
from worker_exhausted_differential import GUARD

LIVE="'2099-01-01T00:00:00Z'"
EXPIRED="'2000-01-01T00:00:00Z'"
def fixture():
    rows={}
    def add(label, expected, *, jobopts=None, traceopts=None, checkpoint=None, updated=None, runtime=None):
        opts=dict(source="local",state="running",attempts=1,max_attempts=5,
                  until=LIVE,stage="subtitle",workflow_stage="subtitle")
        opts.update(jobopts or {})
        item=seed(**opts)
        token=sql(f"SELECT lease_token::text FROM operation_inbox WHERE id='{item[2]}'")
        if runtime:
            sql(f"UPDATE operation_inbox SET runtime_engine={lit(runtime)} WHERE id='{item[2]}'")
        args=dict(checkpoint_lease=token)
        args.update(traceopts or {})
        ident=trace(item,label,**args)
        if checkpoint is not None:
            sql(f"UPDATE translation_agent_runs SET checkpoint={lit(json.dumps(checkpoint))}::jsonb WHERE id='{ident}'")
        if updated:
            sql(f"UPDATE translation_agent_runs SET updated_at={updated} WHERE id='{ident}'")
        rows[label]=(item,ident,expected)
    add("live",False)
    add("live-with-generation-mismatch",False,jobopts={"workflow_generation":2})
    add("live-with-owner-mismatch",False,jobopts={"owner":"python"})
    add("old-token",True,traceopts={"checkpoint_lease":str(uuid4())})
    add("other-job",True,traceopts={"native_job":str(uuid4())})
    add("expired",True,jobopts={"until":EXPIRED})
    add("paused",True,jobopts={"until":EXPIRED,"workflow_state":"paused"})
    add("exhausted",True,jobopts={"until":EXPIRED,"attempts":5})
    add("paused-live",True,jobopts={"workflow_state":"paused"})
    add("wrong-runtime",True,runtime="python")
    add("wrong-stage",True,jobopts={"stage":"download","workflow_stage":"download"})
    add("non-running",True,jobopts={"state":"pending","until":"NULL"})
    add("null-lease",True,jobopts={"until":"NULL"})
    add("other-type",False,traceopts={"kind":"rag_term_research"})
    add("terminal",False,traceopts={"status":"succeeded"})
    add("recent",False,updated="now()+interval '1 hour'")
    add("missing-key",False,checkpoint={"native_lease":"old"})
    add("null-key",True,checkpoint={"native_job_id":None})
    add("malformed",True,checkpoint={"native_job_id":123})
    return rows

def verify(rows,old):
    out={}
    for label,(item,ident,expected) in rows.items():
        prev=old[label];current=state(ident); want=prev["run"].copy()
        if expected:
            assert current["run"]["finished_at"] and current["run"]["updated_at"]!=want["updated_at"],label
            want.update(status="interrupted",error="worker interrupted",
                        finished_at=current["run"]["finished_at"],updated_at=current["run"]["updated_at"])
        assert current["run"]==want and current["events"]==prev["events"],(label,current,prev)
        status=sql(f"SELECT status FROM operation_inbox WHERE id='{item[2]}'")
        out[label]=(current["run"]["status"],current["run"]["error"],status)
    return out

def run_c(env):
    return subprocess.run([str(f.C),"worker-maintenance-tick"],env=env,text=True,capture_output=True,timeout=40)
def counts(p):
    assert p.returncode==0,(p.stdout,p.stderr)
    return {k:int(v) for k,v in (line.rsplit(": ",1) for line in p.stdout.strip().splitlines())}
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-maintenance-") as tmp:
        root=Path(tmp);(root/".asr-broker-v1").write_text("fixture disables broker directory")
        src=root/"guard.c";src.write_text(GUARD);so=root/"guard.so";glog=root/"guard.log"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        setting("workflow.global_pause",{"paused":True})
        setting("youtube.settings",{"home_scan_enabled":False})
        setting("storage.retention",{"days":0})
        env=dict(f.env_for(root,db),VIDEOROLL_V2_REMOTE_RENDER="true",
                 VIDEOROLL_V2_SOURCE_SCANNER="false",VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="false",
                 VIDEOROLL_V2_DUBBING_BACKEND="",LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),
                 GUARD_LOG=str(glog),RUST_LOG="warn")
        rust=fixture();prev={k:state(v[1]) for k,v in rust.items()}
        wanted=sum(v[2] for v in rust.values())
        with (root/"rust-worker.log").open("wb") as stream:
            p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
            try:
                wait(lambda:sql("SELECT count(*) FROM translation_agent_runs WHERE status='interrupted'")==str(wanted),seconds=30)
                assert p.poll() is None
            finally:stop(p)
        rust_result=verify(rust,prev)
        c=fixture();prev={k:state(v[1]) for k,v in c.items()}
        result=counts(run_c(env))
        assert result=={"expired subtitle requeue":1,"paused media reclaim":1,"expired publish quarantine":0,
                        "exhausted job reconcile":1,"translation trace reap":wanted},result
        assert verify(c,prev)==rust_result
        assert all(v==0 for v in counts(run_c(env)).values())
        print("PASS actual guarded Rust worker vs C explicit maintenance tick, exact trace/history, lease requeue/reclaim/exhaustion, idempotence",flush=True)
        # Fail the first stage only; later trace recovery still runs.
        item=seed(source="local",state="running",attempts=1,max_attempts=5,until=EXPIRED,stage="subtitle",workflow_stage="subtitle")
        ident=trace(item,"fail-soft")
        sql(f"""CREATE FUNCTION reject_requeue() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.id='{item[2]}' AND NEW.status='pending' THEN RAISE EXCEPTION 'fixture requeue failure'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER reject_requeue BEFORE UPDATE ON operation_inbox FOR EACH ROW EXECUTE FUNCTION reject_requeue()""")
        try:
            p=run_c(env)
            assert p.returncode==1 and "expired subtitle requeue: PostgreSQL rejected a parameterized query" in p.stderr,p.stderr
            assert "translation trace reap: 1" in p.stdout and state(ident)["run"]["status"]=="interrupted",p.stdout
            assert sql(f"SELECT status FROM operation_inbox WHERE id='{item[2]}'")=="running"
        finally:
            sql("DROP TRIGGER reject_requeue ON operation_inbox; DROP FUNCTION reject_requeue()")
        counts(run_c(env))
        print("PASS fail-soft first-stage error still reaps traces",flush=True)
        # Bounded oldest-first, skip one row lock, then concurrent idempotence.
        item=seed(source="local",stage="subtitle",workflow_stage="subtitle")
        ids=[trace(item,f"bounded-{i}") for i in range(102)]
        for i,ident in enumerate(ids):
            sql(f"UPDATE translation_agent_runs SET updated_at='2001-01-01'::timestamptz+interval '{i} seconds' WHERE id='{ident}'")
        with subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                              text=True,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,bufsize=1) as holder:
            holder.stdin.write(f"BEGIN; SELECT id FROM translation_agent_runs WHERE id='{ids[0]}' FOR UPDATE;\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()==ids[0]
            assert counts(run_c(env))["translation trace reap"]==100
            assert state(ids[0])["run"]["status"]==state(ids[-1])["run"]["status"]=="running"
            assert all(state(i)["run"]["status"]=="interrupted" for i in ids[1:-1])
            holder.stdin.write("COMMIT;\n");holder.stdin.flush();holder.stdin.close();holder.wait(timeout=10)
        with ThreadPoolExecutor(max_workers=4) as pool:
            assert sum(counts(p)["translation trace reap"] for p in pool.map(lambda _:run_c(env),range(4)))==2
        assert all(state(i)["run"]["status"]=="interrupted" for i in ids)
        assert sql("SELECT count(*) FROM assets")=="0"
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        marks=glog.read_text().splitlines()
        assert "allow-pg" in marks and "deny-unix" in marks and set(marks)<={"allow-pg","deny-unix"},marks
        print("PASS limit 100 oldest-first, SKIP LOCKED, concurrent idempotence, zero claims/assets/network",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
