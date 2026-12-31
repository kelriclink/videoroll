#!/usr/bin/env python3
"""Guarded Rust Worker startup versus explicit C local reboot recovery."""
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
from worker_exhausted_differential import GUARD

HOST=Path("/etc/hostname").read_text().strip()
BOOT=Path("/proc/sys/kernel/random/boot_id").read_text().strip()
OLD=str(uuid4())
LIVE="'2099-01-01T00:00:00Z'"
STAMP="'2001-01-01T00:00:00Z'"
HELD_MIRRORS={"unrelated","foreign-owner","queued-leased"}

def fixture():
    out={}
    def add(label,expected,*,opts=None,event=None,mirror=None,runtime=None,event_kind="job.claimed",foreign_flow=False):
        defaults=dict(source="local",state="running",attempts=2,max_attempts=5,
                      until=LIVE,stage="subtitle",workflow_stage="subtitle")
        defaults.update(opts or {})
        t,w,j=seed(**defaults)
        token=sql(f"SELECT lease_token::text FROM operation_inbox WHERE id='{j}'")
        sql(f"UPDATE operation_inbox SET lease_owner='old',heartbeat_at={STAMP},last_error='keep last error',updated_at={STAMP},available_at={STAMP} WHERE id='{j}'")
        if runtime:
            sql(f"UPDATE operation_inbox SET runtime_engine={lit(runtime)} WHERE id='{j}'")
        details={"lease_token":token,"host":HOST,"boot_id":OLD}
        if event is not False:
            details.update(event or {})
            if details.get("erase_boot"):
                details.pop("boot_id");details.pop("erase_boot")
            event_flow=seed(source="local")[1] if foreign_flow else w
            sql(f"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at) VALUES(gen_random_uuid(),'{event_flow}','{j}',{lit(event_kind)},{lit(json.dumps(details))}::jsonb,{STAMP})")
        if mirror:
            key=f"ordinary-test:{j}" if mirror!="unrelated" else f"unrelated:{j}"
            state_="queued" if mirror in ("queued","queued-leased") else "running"
            # A matching owner is the lease token, not the operation's 'old' label.
            if mirror=="queued":
                owner=until=heartbeat="NULL"
            else:
                owner=lit("old" if mirror=="foreign-owner" else token)
                until,heartbeat=LIVE,STAMP
            sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at,updated_at) VALUES('{j}','{t}','{state_}','{key}',{owner},{until},{heartbeat},{STAMP})")
        out[label]=((t,w,j),expected,mirror)
    for stage in ("download","render","dubbing"):
        add(stage,True,opts={"stage":stage,"workflow_stage":stage})
    add("subtitle",True,mirror="matching")
    add("unrelated-key",False,mirror="unrelated")
    add("foreign-owner",False,mirror="foreign-owner")
    add("expired-main-live-foreign-owner",False,mirror="foreign-owner",opts={"until":STAMP})
    add("queued-leased",False,mirror="queued-leased")
    add("queued-mirror",True,mirror="queued")
    add("current-stage-mismatch",True,opts={"workflow_stage":"render"})
    add("final-attempt-live",True,opts={"attempts":5})
    add("zero-attempt",True,opts={"attempts":0})
    add("null-lease",True,opts={"until":"NULL"})
    add("wrong-host",False,event={"host":"not-this-host"})
    add("null-host",False,event={"host":None})
    add("wrong-event-kind",False,event_kind="job.fixture")
    add("wrong-event-workflow",False,foreign_flow=True)
    add("same-boot",False,event={"boot_id":BOOT})
    add("null-boot",False,event={"boot_id":None})
    add("missing-boot",False,event={"erase_boot":True})
    add("old-token",False,event={"lease_token":str(uuid4())},mirror="matching")
    add("no-event",False,event=False)
    add("paused",False,opts={"workflow_state":"paused"})
    add("generation",False,opts={"workflow_generation":2})
    add("canceled",False,opts={"task_state":"canceled"})
    add("python-owner",False,opts={"owner":"python"})
    add("other-runtime",False,runtime="python")
    add("pending",False,opts={"state":"pending","until":"NULL"})
    add("publish",False,opts={"stage":"publish","workflow_stage":"publish"})
    add("cleanup",False,opts={"stage":"cleanup","workflow_stage":"cleanup"})
    return out

def snapshot(item):
    t,w,j=item
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(x) FROM tasks x WHERE id='{t}'),
      'flow',(SELECT to_jsonb(x) FROM pipeline_runs x WHERE id='{w}'),
      'job',(SELECT to_jsonb(x) FROM operation_inbox x WHERE id='{j}'),
      'mirror',(SELECT to_jsonb(x) FROM subtitle_jobs x WHERE id='{j}'),
      'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(kind,details) ORDER BY created_at,id),'[]') FROM workflow_events WHERE job_id='{j}'))"""))

def verify(cases,old):
    out={}
    for label,(item,expected,mirror) in cases.items():
        prev=old[label];now=snapshot(item)
        assert now["task"]==prev["task"] and now["flow"]==prev["flow"],label
        if expected:
            job=prev["job"].copy()
            assert now["job"]["updated_at"]!=job["updated_at"]
            assert now["job"]["available_at"]!=job["available_at"]
            job.update(status="pending",attempt_count=max(0,job["attempt_count"]-1),lease_token=None,lease_owner=None,lease_until=None,
                       available_at=now["job"]["available_at"],updated_at=now["job"]["updated_at"])
            assert now["job"]==job,(label,now["job"],job)
            wanted=prev["mirror"]
            if mirror=="matching":
                wanted=wanted.copy()
                assert now["mirror"]["updated_at"]!=wanted["updated_at"]
                wanted.update(status="queued",lease_owner=None,lease_until=None,heartbeat_at=None,updated_at=now["mirror"]["updated_at"])
            assert now["mirror"]==wanted,label
            assert now["events"]==prev["events"]+[["job.reboot_recovered",{"stage":job["stage"],"reason":"previous host boot ended"}]],label
        elif mirror in HELD_MIRRORS:
            held=["job.reboot_held",{"stage":"subtitle","reason":"subtitle mirror ownership conflict",
                                    "lease_token":prev["job"]["lease_token"]}]
            assert now==dict(prev,events=prev["events"]+[held]),(label,now,prev)
        else:
            assert now==prev,(label,now,prev)
        out[label]=(now["job"]["status"],now["job"]["attempt_count"],now["job"]["lease_token"] is None,
                    now["job"]["lease_owner"],now["job"]["lease_until"],now["job"]["heartbeat_at"],now["job"]["last_error"],
                    None if not now["mirror"] else now["mirror"]["status"])
    return out

def run_c(env):
    p=subprocess.run([str(f.C),"worker-reboot-recovery-tick"],env=env,text=True,capture_output=True,timeout=40)
    assert p.returncode==0,(p.stdout,p.stderr)
    return p.stdout.strip()
def recovered():
    return int(sql("SELECT count(*) FROM workflow_events WHERE kind='job.reboot_recovered'"))
def held():
    return int(sql("SELECT count(*) FROM workflow_events WHERE kind='job.reboot_held'"))
def seed_old():
    item=seed(source="local",state="running",attempts=2,max_attempts=5,until=LIVE,stage="subtitle",workflow_stage="subtitle")
    token=sql(f"SELECT lease_token::text FROM operation_inbox WHERE id='{item[2]}'")
    details=json.dumps({"host":HOST,"boot_id":OLD,"lease_token":token})
    sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
          VALUES(gen_random_uuid(),'{item[1]}','{item[2]}','job.claimed',{lit(details)}::jsonb);
        INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)
          SELECT id,task_id,'running',operation_key,lease_token::text,lease_until,now()
          FROM operation_inbox WHERE id='{item[2]}'""")
    return item

# Test-only cardinality injection: a nonempty real candidate result is
# reported as 100001 to exercise the fail-before-copy allocation gate.
# Earlier canceled/python-owner candidates remain selected but no-op under
# the exact original UPDATE guards, so this result need not be singleton.
CAP_GUARD=r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <libpq-fe.h>
#include <string.h>
static const PGresult *candidate;
PGresult *PQexecParams(PGconn *conn,const char *query,int count,const Oid *types,
    const char *const *values,const int *lengths,const int *formats,int result_format) {
    PGresult *(*actual)(PGconn *,const char *,int,const Oid *,const char *const *,
        const int *,const int *,int)=dlsym(RTLD_NEXT,"PQexecParams");
    PGresult *r=actual(conn,query,count,types,values,lengths,formats,result_format);
    const char *prefix="SELECT j.id::text,j.task_id::text,j.workflow_id::text,j.lease_token::text FROM vr2_jobs j";
    if (query && !strncmp(query,prefix,strlen(prefix)) && strstr(query," LIMIT 100001") &&
        PQnfields(r)==4) candidate=r;
    return r;
}
int PQntuples(const PGresult *r) {
    int (*actual)(const PGresult *)=dlsym(RTLD_NEXT,"PQntuples");
    if (r && r==candidate && actual(r)>0) return 100001;
    return actual(r);
}
"""

def main():
    assert HOST and BOOT and OLD!=BOOT
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-reboot-") as tmp:
        root=Path(tmp);(root/".asr-broker-v1").write_text("fixture disables broker directory")
        src=root/"guard.c";src.write_text(GUARD);so=root/"guard.so";glog=root/"guard.log"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        setting("workflow.global_pause",{"paused":True})
        setting("youtube.settings",{"home_scan_enabled":False})
        setting("storage.retention",{"days":0})
        env=dict(f.env_for(root,db),VIDEOROLL_V2_REMOTE_RENDER="false",
                 VIDEOROLL_V2_SOURCE_SCANNER="false",VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="false",
                 VIDEOROLL_V2_DUBBING_BACKEND="",LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),
                 GUARD_LOG=str(glog),RUST_LOG="warn")
        rust=fixture();prev={k:snapshot(v[0]) for k,v in rust.items()}
        n=sum(v[1] for v in rust.values())
        conflicts=sum(v[2] in HELD_MIRRORS for v in rust.values())
        before_claims=sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")
        with (root/"rust-worker.log").open("wb") as stream:
            p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
            try:
                wait(lambda:recovered()==n and held()==conflicts,seconds=30)
                assert p.poll() is None
            finally:stop(p)
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")==before_claims
        reference=verify(rust,prev)
        c=fixture();prev={k:snapshot(v[0]) for k,v in c.items()}
        for override in ({"VIDEOROLL_V2_REMOTE_RENDER":"true"},{"VIDEOROLL_V2_WORKER_GATEWAY":"http://127.0.0.1:1"}):
            assert "skipped" in run_c(dict(env,**override))
            assert all(snapshot(v[0])==prev[k] for k,v in c.items())
        before_claims=sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")
        assert run_c(dict(env,VIDEOROLL_V2_WORKER_GATEWAY=" \u3000\u0085 "))==f"previous-boot recovery: {n}"
        assert recovered()==2*n and verify(c,prev)==reference
        assert run_c(env)=="previous-boot recovery: 0"
        assert verify(c,prev)==reference
        assert held()==2*conflicts
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")==before_claims
        print(f"PASS actual Rust startup vs explicit C previous-boot recovery: {len(c)} cases, exact refund/heartbeat/mirror/event/parent, gates and replay",flush=True)
        # Replace the lease while C blocks behind the original task lock.
        item=seed_old();before=snapshot(item)
        with subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                              text=True,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,bufsize=1) as holder:
            holder.stdin.write(f"BEGIN; SELECT id FROM tasks WHERE id='{item[0]}' FOR UPDATE;\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()==item[0]
            p=subprocess.Popen([str(f.C),"worker-reboot-recovery-tick"],env=env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            try:
                wait(lambda:sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE%'")=="1",seconds=10)
                token=str(uuid4())
                holder.stdin.write(f"UPDATE operation_inbox SET lease_token='{token}' WHERE id='{item[2]}'; "
                                   f"UPDATE subtitle_jobs SET lease_owner='{token}' WHERE id='{item[2]}'; COMMIT;\n");holder.stdin.flush()
                stdout,stderr=p.communicate(timeout=20)
                assert p.returncode==0 and stdout.strip()=="previous-boot recovery: 0",(stdout,stderr)
                before["job"]["lease_token"]=before["mirror"]["lease_owner"]=token
                assert snapshot(item)==before
                assert recovered()==2*n
            finally:
                if p.poll() is None:stop(p)
            holder.stdin.close();holder.wait(timeout=10)
        # Original and C must both roll back the complete row transaction
        # when the committed reboot event cannot be inserted.
        item=seed_old();before=snapshot(item)
        sql(f"""CREATE FUNCTION reject_reboot_event() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.job_id='{item[2]}' AND NEW.kind='job.reboot_recovered' THEN
                RAISE EXCEPTION 'fixture rejected reboot event'; END IF; RETURN NEW; END $$;
            CREATE TRIGGER reject_reboot_event BEFORE INSERT ON workflow_events
            FOR EACH ROW EXECUTE FUNCTION reject_reboot_event()""")
        try:
            log=root/"rust-reboot-failure.log"
            with log.open("wb") as stream:
                p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
                try:
                    wait(lambda:"previous-boot recovery unavailable" in log.read_text(),seconds=30)
                    assert p.poll() is None
                finally:stop(p)
            assert snapshot(item)==before
            p=subprocess.run([str(f.C),"worker-reboot-recovery-tick"],env=env,text=True,capture_output=True,timeout=40)
            assert p.returncode==1 and "previous-boot recovery:" in p.stderr,(p.stdout,p.stderr)
            assert snapshot(item)==before
        finally:
            sql("DROP TRIGGER reject_reboot_event ON workflow_events; DROP FUNCTION reject_reboot_event()")
        print("PASS real Rust/C event failure rolls back refund and preserves claim",flush=True)
        # A synthetic oversized PG result cardinality is held entirely before
        # any real row is copied or refunded; no costly 100001 real rows.
        capsrc=root/"cap.c";capso=root/"cap.so";capsrc.write_text(CAP_GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra","-I/usr/include/postgresql",str(capsrc),"-ldl","-o",str(capso)],check=True)
        p=subprocess.run([str(f.C),"worker-reboot-recovery-tick"],env=dict(env,LD_PRELOAD=f"{capso}:{so}"),
                         text=True,capture_output=True,timeout=40)
        assert p.returncode==1 and "candidate snapshot exceeds safety bound" in p.stderr,(p.stdout,p.stderr)
        assert snapshot(item)==before
        assert run_c(env)=="previous-boot recovery: 1"
        print("PASS injected count 100001 fails before copy/refund, normal retry recovers only eligible row",flush=True)
        # No 100-row prefix truncation; exact concurrent token refund.
        sql(f"""CREATE TEMP TABLE reboot_bulk AS SELECT gen_random_uuid() AS task,gen_random_uuid() AS flow,
                 gen_random_uuid() AS job,gen_random_uuid() AS token FROM generate_series(1,101);
            INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
              SELECT task,'local','own','created','rust',100 FROM reboot_bulk;
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
              SELECT flow,task,1,'running','download' FROM reboot_bulk;
            INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,lease_token,lease_until,runtime_engine,available_at)
              SELECT job,'reboot-bulk:'||job,'running','{{}}',flow,task,'download',1,1,5,token,{LIVE},'rust-v2',now() FROM reboot_bulk;
            INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
              SELECT gen_random_uuid(),flow,job,'job.claimed',jsonb_build_object('host',{lit(HOST)}::text,'boot_id',{lit(OLD)}::text,'lease_token',token::text) FROM reboot_bulk;""")
        with ThreadPoolExecutor(max_workers=4) as pool:
            counts=[int(x.split(": ")[1]) for x in pool.map(lambda _:run_c(env),range(4))]
        assert sum(counts)==101,counts
        assert sql("SELECT count(*) FROM operation_inbox WHERE operation_key LIKE 'reboot-bulk:%' AND status='pending' AND attempt_count=0 AND lease_token IS NULL")=="101"
        assert recovered()==2*n+102
        assert sql("SELECT count(*) FROM assets")=="0"
        marks=glog.read_text().splitlines()
        assert "allow-pg" in marks and "deny-unix" in marks and set(marks)<={"allow-pg","deny-unix"},marks
        print("PASS replacement lease race, 101 rows without silent cap, four-way concurrent exactly-once refund, zero external network/assets",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
