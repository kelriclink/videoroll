#!/usr/bin/env python3
"""Compare old C claim-only behavior before/after manual-enqueued SQL expansion.

Same synthetic PostgreSQL container, exact base/test driver and patched driver,
only four claim selectors. No worker loop, probe, transfer, HTTP or real DB.
Fixture setup/teardown is restricted to generated IDs in the owned PG.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
from uuid import uuid4, UUID

from source_recovery_differential import literal
from render_management_canonical_read_differential import PrivatePG

BASE=Path(os.environ["VR_OLD_CLAIM_BASE_BINARY"])
PATCHED=Path(os.environ["VR_OLD_CLAIM_PATCHED_BINARY"])
FIXED="2026-01-01T00:00:00Z"
PAST="2026-01-02T00:00:00Z"
FUTURE="2099-01-01T00:00:00Z"
MAN={"manual_download_only":True}
ENQ={**MAN,"manual_download_enqueued":True}
REC={"source_recovery":{}}
SELECTORS={"claim","claim-ordinary","claim-recovery","claim-ordinary-next"}
PG=None

def sql(q):
    assert PG is not None
    return PG.sql(q)

def fences():
    for path,name in ((BASE,"VR_OLD_CLAIM_BASE_SHA256"),(PATCHED,"VR_OLD_CLAIM_PATCHED_SHA256")):
        expected=os.environ[name]
        assert re.fullmatch("[0-9a-f]{64}",expected) and path.is_absolute() and path.is_file()
        with path.open("rb") as f:assert hashlib.file_digest(f,"sha256").hexdigest()==expected
    assert BASE.resolve()!=PATCHED.resolve()

def check_netns():
    assert not any("proxy" in k.lower() or k.startswith("DOCKER_") for k in os.environ)
    links=json.loads(subprocess.check_output(["ip","-json","link","show"],text=True))
    assert len(links)==1 and links[0]["ifname"]=="lo" and "UP" in links[0]["flags"]
    for family in ("-4","-6"):
        assert json.loads(subprocess.check_output(["ip","-json",family,"route","show"],text=True))==[]
    a,b=os.stat("/proc/self/ns/net"),os.stat("/proc/1/ns/net")
    assert (a.st_dev,a.st_ino)!=(b.st_dev,b.st_ino)

def item(cfg=None, **opts):
    return dict(t=str(uuid4()),w=str(uuid4()),j=str(uuid4()),prior_token=str(uuid4()),
      cfg={} if cfg is None else cfg, state="pending", attempts=0, max_attempts=4,
      source="youtube", license="authorized", owner="rust", task_state="created",
      flow_state="running", stage="download", cursor="download", generation=1,
      job_generation=1, available=FIXED, lease=None, priority=100, size=4194304, **{}) | opts

def setting(key,v):
    assert key in ("workflow.global_pause","workflow.youtube_download_concurrency")
    sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES({literal(key)},"
        f"{literal(json.dumps(v))}::jsonb,1,'{FIXED}') ON CONFLICT(key) DO UPDATE SET "
        f"value_json=excluded.value_json,version=excluded.version,updated_at=excluded.updated_at")

def seed(e):
    t,w,j=e["t"],e["w"],e["j"]
    lease=literal(e["lease"]) if e["lease"] else "NULL"
    token=literal(e["prior_token"]) if e["state"]=="running" else "NULL"
    sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,download_stage_total_bytes)
      VALUES('{t}',{literal(e['source'])},{literal(e['license'])},{literal(e['task_state'])},
        {literal(e['owner'])},{e['priority']},{e['size']});
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
      VALUES('{w}','{t}',{e['generation']},{literal(e['flow_state'])},{literal(e['cursor'])},{literal(json.dumps(e['cfg']))}::jsonb);
      INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,status,
        request_json,max_attempts,attempt_count,lease_token,lease_until,runtime_engine,available_at,
        created_at,updated_at,started_at,last_error,bili_sync_next_attempt_at,bili_sync_reference_deadline)
      VALUES('{j}','{w}','{t}',{literal(e['stage'])},{e['job_generation']},'vr2:{w}:{e['stage']}:{e['job_generation']}',
        {literal(e['state'])},'{{"marker":"synthetic"}}',{e['max_attempts']},{e['attempts']},
        {token},{lease},'rust-v2',{literal(e['available'])},'{FIXED}','{FIXED}',
        {'NULL' if e['state']!='running' else literal(FIXED)},'prior-fixture',
        '{FIXED}','{FIXED}'::timestamptz+interval '7 days')""")

def clear(items,legacy):
    # All IDs generated solely within this test; all tables inside owned PG.
    for e in items:
        sql(f"DELETE FROM workflow_events WHERE job_id='{e['j']}';"
            f"DELETE FROM operation_inbox WHERE id='{e['j']}';"
            f"DELETE FROM vr2_workflows WHERE id='{e['w']}';"
            f"DELETE FROM tasks WHERE id='{e['t']}'")
    if legacy:sql(f"DELETE FROM operation_inbox WHERE id='{legacy}'")

def raw(e):
    j=e["j"]
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'job',(SELECT to_jsonb(j) FROM vr2_jobs j WHERE id='{j}'),
      'inbox',(SELECT to_jsonb(i) FROM operation_inbox i WHERE id='{j}'),
      'events',(SELECT COALESCE(jsonb_agg(to_jsonb(x) ORDER BY created_at,id),'[]'::jsonb)
                  FROM workflow_events x WHERE job_id='{j}'))"""))

def exec_claim(root,db,binary,kind,selected,echo=False):
    assert kind in SELECTORS and ((kind=="claim-ordinary-next")==(selected is None))
    args=[str(binary.resolve(strict=True)),kind,db]
    if selected:args += [selected["t"],selected["w"]]
    args += ["180"]
    trace=root/(str(uuid4())+".trace")
    env={"PATH":os.environ["PATH"],"HOME":str(root)}
    if echo:env["VIDEOROLL_V2_DUBBING_BACKEND"]="index-echo"
    result=subprocess.run(["strace","-f","-qq","-s","1024","-e","trace=execve,execveat,connect",
        "-o",str(trace),*args],env=env,capture_output=True,text=True,timeout=25)
    assert result.returncode==0,(kind,result.returncode,result.stderr[-500:])
    lines=trace.read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    assert len(execs)==1 and f'execve({json.dumps(args[0])}, {json.dumps(args)},' in execs[0] and "= 0" in execs[0]
    conns=[l for l in lines if "connect(" in l]
    pg='sun_path='+json.dumps(str(root/"pg"/".s.PGSQL.5432"))
    allowed=[l for l in conns if ("AF_UNIX" in l and pg in l) or
        ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l)]
    assert any(pg in l for l in conns) and conns==allowed
    return json.loads(result.stdout)

def canonical(e,before,after,receipt):
    if not receipt.get("claimed") or receipt["job_id"]!=e["j"]:
        assert after==before,(e,after,before)
        return after
    assert set(receipt)=={"claimed","job_id","workflow_id","task_id","lease_token","attempts","max_attempts"}
    token=receipt["lease_token"]
    assert str(UUID(token))==token and token!=e["prior_token"]
    assert receipt["task_id"]==e["t"] and receipt["workflow_id"]==e["w"]
    assert receipt["attempts"]==e["attempts"]+1 and receipt["max_attempts"]==e["max_attempts"]
    assert len(after["events"])==1 and not before["events"]
    event=after["events"][0]
    assert event["kind"]=="job.claimed" and event["job_id"]==e["j"] and event["workflow_id"]==e["w"]
    details=event["details"]
    assert details=={"stage":"download","attempts":receipt["attempts"],"previous_state":e["state"],
        "previous_lease_until":before["job"]["lease_until"],"lease_token":token,
        "boot_id":Path("/proc/sys/kernel/random/boot_id").read_text().strip(),"host":socket.gethostname()}
    assert str(UUID(event["id"]))==event["id"]
    for name,status_key,attempt_key in (("job","state","attempts"),("inbox","status","attempt_count")):
        row=after[name];prior=before[name]
        assert row[status_key]=="running" and row[attempt_key]==receipt["attempts"] and row["lease_token"]==token
        assert row["lease_until"] and row["updated_at"] and row["started_at"]
        if prior["started_at"]:assert row["started_at"]==prior["started_at"]
        else:assert row["started_at"]==row["updated_at"]
        # Claim's only varying fields. Keep all other actual row fields exact.
        varying={status_key,attempt_key,"lease_token","lease_until","updated_at","started_at"}
        assert {k:v for k,v in row.items() if k not in varying}=={k:v for k,v in prior.items() if k not in varying}
        row["lease_token"]="NEW_TOKEN";row["lease_until"]="NEW_LEASE";row["updated_at"]="NEW_UPDATED"
        if not prior["started_at"]:row["started_at"]="NEW_STARTED"
    assert sql(f"SELECT (lease_until BETWEEN clock_timestamp()+interval '150 seconds' AND clock_timestamp()+interval '181 seconds')::text FROM operation_inbox WHERE id='{e['j']}'")=="true"
    details["lease_token"]="NEW_TOKEN";event["id"]="NEW_EVENT";event["created_at"]="NEW_EVENT_TIME"
    return after

def paired(root,db,name,kind,items,expected,*,selected=0,pause=False,cap=2,echo=False,legacy=False):
    # Legacy active fixture uses exact generated ID with no workflow/task.
    legacy_id=str(uuid4()) if legacy else None
    outputs=[]
    for binary in (BASE,PATCHED):
        setting("workflow.global_pause",{"paused":pause})
        setting("workflow.youtube_download_concurrency",{"max_concurrent":cap})
        try:
            for e in items:seed(e)
            if legacy_id:
                sql(f"""INSERT INTO operation_inbox(id,operation_key,status,request_json,lease_until,created_at,updated_at)
                  VALUES('{legacy_id}','youtube-download:{legacy_id}','processing','{{}}','{FUTURE}','{FIXED}','{FIXED}')""")
            before=[raw(e) for e in items]
            receipt=exec_claim(root,db,binary,kind,None if kind=="claim-ordinary-next" else items[selected],echo)
            if expected is None:assert receipt=={"claimed":False},(name,receipt)
            else:assert receipt.get("claimed") and receipt["job_id"]==items[expected]["j"],(name,receipt)
            after=[raw(e) for e in items]
            value=[canonical(e,b,a,receipt) for e,b,a in zip(items,before,after)]
            outputs.append(value)
        finally:clear(items,legacy_id)
    assert outputs[0]==outputs[1],(name,outputs)
    print("PASS old claim base/patched",name,flush=True)

def main():
    global PG
    if not __debug__:raise RuntimeError("fixture requires assertions enabled")
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    check_netns();fences()
    with tempfile.TemporaryDirectory(prefix="vr-old-claim-regression-") as tmp:
        root=Path(tmp);pg=PrivatePG(root)
        try:
            db=pg.init();PG=pg
            cases=[
            ("manual","claim",item(MAN),True),("manual enqueued compatible","claim",item(ENQ),True),
            ("manual string flag","claim",item({"manual_download_only":"true"}),False),
            ("manual ordinary excluded","claim",item(),False),
            ("manual recovery excluded","claim",item({**MAN,**REC}),False),
            ("ordinary","claim-ordinary",item(),True),
            ("ordinary false flag","claim-ordinary",item({"manual_download_only":False}),True),
            ("ordinary string flag","claim-ordinary",item({"manual_download_only":"true"}),True),
            ("ordinary manual excluded","claim-ordinary",item(ENQ),False),
            ("ordinary recovery excluded","claim-ordinary",item(REC),False),
            ("recovery","claim-recovery",item(REC),True),
            ("recovery manual compatible","claim-recovery",item({**MAN,**REC}),True),
            ("recovery null excluded","claim-recovery",item({"source_recovery":None}),False),
            ("recovery unknown license","claim-recovery",item(REC,license="unknown"),False),
            ("recovery local excluded","claim-recovery",item(REC,source="local"),False),
            ("recovery publishing excluded","claim-recovery",item(REC,task_state="publishing"),False),
            ("ordinary foreign owner","claim-ordinary",item(owner="python"),False),
            ("ordinary canceled","claim-ordinary",item(task_state="canceled"),False),
            ("manual stale generation","claim",item(MAN,generation=2),False),
            ("ordinary wrong cursor","claim-ordinary",item(cursor="subtitle"),False),
            ("ordinary failed workflow","claim-ordinary",item(flow_state="failed"),False),
            ("manual exhausted","claim",item(MAN,attempts=4),False),
            ("ordinary future","claim-ordinary",item(available=FUTURE),False),
            ("manual active lease","claim",item(MAN,state="running",attempts=1,lease=FUTURE),False),
            ("manual expired lease","claim",item(MAN,state="running",attempts=1,lease=PAST),True),
            ("recovery expired lease","claim-recovery",item(REC,state="running",attempts=1,lease=PAST),True)]
            for name,kind,e,yes in cases:paired(root,db,name,kind,[e],0 if yes else None)
            for kind,cfg in (("claim",MAN),("claim-ordinary",{}),("claim-recovery",REC)):
                paired(root,db,kind+" paused",kind,[item(cfg)],None,pause=True)
                paired(root,db,kind+" native cap",kind,[item(cfg),item(state="running",attempts=1,lease=FUTURE)],None,cap=1)
                paired(root,db,kind+" legacy cap",kind,[item(cfg)],None,cap=1,legacy=True)
            nextkind="claim-ordinary-next"
            paired(root,db,"next empty",nextkind,[],None)
            paired(root,db,"next priority",nextkind,[item(priority=100),item(priority=101),item(ENQ,priority=200)],1)
            paired(root,db,"next size",nextkind,[item(size=8388608),item(size=4194304)],1)
            paired(root,db,"next expired",nextkind,[item(state="running",attempts=1,lease=PAST)],0)
            paired(root,db,"next paused",nextkind,[item()],None,pause=True)
            paired(root,db,"next Echo",nextkind,[item()],None,echo=True)
            paired(root,db,"next active cap",nextkind,[item(),item(state="running",attempts=1,lease=FUTURE)],None,cap=1)
            print("PASS",len(cases)+9+7,"base/patched old claim cases; no worker execution",flush=True)
        finally:
            try:pg.cleanup()
            finally:PG=None;fences()

if __name__=="__main__":main()
