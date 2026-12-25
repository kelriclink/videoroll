#!/usr/bin/env python3
"""Private native_events=false actual reconcile_native_sau transaction.
No live receipt acquisition, credentials, accounts, dispatcher or publication.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
from uuid import UUID
from knowledge_canonical_get_differential import Fixture, namespace_check, PATH
from publish_parent_settle_differential import (TASK,FLOW,JOB,BATCH,OTHER,STAMP,PARENT,ERROR,
    TABLES,lit,js,snapshot,seed,check_trace,check_stamp)

RECEIPT="20000000-0000-4000-8000-000000000001"
RECEIPT2="20000000-0000-4000-8000-000000000002"
RECEIPT3="20000000-0000-4000-8000-000000000003"
OLDER="20000000-0000-4000-8000-000000000004"
NEWER="20000000-0000-4000-8000-000000000005"
ACCOUNT="20000000-0000-4000-8000-000000000006"
BILI={"platform":"bilibili"}
DOUYIN={"platform":"douyin"}
T0="2026-01-02T00:00:00Z"
T1="2026-01-03T00:00:00Z"

def receipt(id,platform="bilibili",state="submitting",account=None,response=None,external_id=None,
            external_url=None,created=T0,updated=T0):
    return dict(id=id,platform=platform,state=state,account=account,response=response,external_id=external_id,
                external_url=external_url,created=created,updated=updated)
def other(id,expected,state,created,finished=None):
    return dict(id=id,expected=expected,state=state,created=created,finished=finished)
def fixture(f,c):
    f.sql(f"DELETE FROM publish_jobs WHERE task_id='{TASK}';DELETE FROM publish_batches WHERE task_id='{TASK}' AND id<>'{BATCH}'")
    seed(f,c["request"],**c.get("parent_opts",{}))
    f.sql(f"""UPDATE publish_batches SET expected_targets={js(c["expected"])},outcomes_json={js(c["outcomes"])},
            state={lit(c["prior"])},finished_at={lit(c["finished"])},created_at='{T0}' WHERE id='{BATCH}';
            UPDATE tasks SET status={lit(c["task_status"])}::task_status,error_code='OLD',error_message='old' WHERE id='{TASK}'""")
    for row in c["other"]:
        f.sql(f"""INSERT INTO publish_batches(id,task_id,state,expected_targets,created_at,updated_at,finished_at)
           VALUES('{row["id"]}','{TASK}',{lit(row["state"])},{js(row["expected"])},{lit(row["created"])},'{STAMP}',{lit(row["finished"])})""")
    for r in c["receipts"]:
        f.sql(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,state,response_json,external_id,external_url,created_at,updated_at)
           VALUES('{r["id"]}','{TASK}','{BATCH}',{lit(r["platform"])},{lit(r["account"])},{lit(r["state"])},
                  {js(r["response"]) if r["response"] is not None else "NULL"},{lit(r["external_id"])},
                  {lit(r["external_url"])},{lit(r["created"])},{lit(r["updated"])})""")
def run(binary,rust,f,marker,parent,c):
    argv=[str(binary)]
    if rust:argv+=["--exact","bilibili_batch_reconcile_v1::parent_settle_fixture::actual_parent_settle","--ignored","--nocapture"]
    env=dict(f.env,VR_B65_ROOT=str(f.root),VR_B65_MARKER=marker,VR_B65_PASSWORD=f.password,
             VR_B65_PARENT_NETNS=parent,VR_B65_TASK=TASK,VR_B65_BATCH=BATCH,
             VR_B65_REQUEST="{}",VR_B65_TARGET="active",VR_B66_RECEIPT_JOB=RECEIPT,
             VR_B66_RECEIPT_STATE=c["new_state"])
    trace=f.root/("reconcile-trace-"+secrets.token_hex(8))
    p=subprocess.run(["strace","-ff","-qq","-s","1024","-e","trace=execve,execveat,connect",
                      "-o",str(trace),*argv],env=env,capture_output=True,text=True,timeout=30)
    check_trace(trace,argv,f)
    assert p.returncode==0,"private driver failed"
    lines=[line.split("B65_PARENT ",1)[1].strip() for line in p.stdout.splitlines() if "B65_PARENT " in line]
    assert len(lines)==1
    return lines[0]
def get(s,table,id):
    return next(r for r in s[table] if r["id"]==id)
def normalized_delta(before,after):
    result={}
    for t in TABLES:
        old={r["id"]:r for r in before[t]};new={r["id"]:r for r in after[t]}
        assert old.keys()<=new.keys()
        changes=[]
        for k,row in old.items():
            changed={name:v for name,v in new[k].items() if row[name]!=v}
            for name in ("updated_at","finished_at"):
                if name in changed and changed[name] is not None:
                    check_stamp(changed[name]);changed[name]="transaction-time"
            if changed:changes.append((k,changed))
        for k in new.keys()-old.keys():
            assert t=="workflow_events"
            row=dict(new[k]);UUID(row.pop("id"));check_stamp(row.pop("created_at"))
            changes.append(("new-event",row))
        if changes:result[t]=changes
    return result
def expected(before,after,c):
    if c["expect"]!="OK":
        assert before==after
        return {}
    assert before["outbox_events"]==after["outbox_events"]
    delta=normalized_delta(before,after)
    wanted_receipt=dict(get(before,"publish_jobs",RECEIPT));wanted_receipt["state"]=c["new_state"]
    assert get(after,"publish_jobs",RECEIPT)==wanted_receipt
    for r in before["publish_jobs"]:
        if r["id"]!=RECEIPT:assert get(after,"publish_jobs",r["id"])==r
    old=get(before,"publish_batches",BATCH);new=get(after,"publish_batches",BATCH)
    at=check_stamp(new["updated_at"])
    assert old["updated_at"]!=new["updated_at"]
    want=dict(old,state=c["batch_state"],updated_at=new["updated_at"])
    if c["batch_state"]=="active":want["finished_at"]=None
    elif c["batch_state"]=="succeeded" and old["state"]!="succeeded" or old["finished_at"] is None:
        assert check_stamp(new["finished_at"])==at
        want["finished_at"]=new["finished_at"]
    assert new==want
    for r in before["publish_batches"]:
        if r["id"]!=BATCH:assert get(after,"publish_batches",r["id"])==r
    mutable={"publish_jobs","publish_batches"}
    if c["task_result"] is not None:
        t=dict(get(before,"tasks",TASK))
        actual=get(after,"tasks",TASK)
        if t["status"]!="canceled":
            status,code,message=c["task_result"]
            assert check_stamp(actual["updated_at"])==at
            t.update(status=status,error_code=code,error_message=message,updated_at=actual["updated_at"])
            mutable.add("tasks")
        assert actual==t
    if c["parent_result"]:
        success=c["batch_state"]=="succeeded";state="succeeded" if success else "unknown"
        value={"batch_id":BATCH,"confirmed":success,"batch_state":c["batch_state"]}
        flow=dict(get(before,"pipeline_runs",FLOW));job=dict(get(before,"operation_inbox",JOB))
        actual_flow=get(after,"pipeline_runs",FLOW);actual_job=get(after,"operation_inbox",JOB)
        assert check_stamp(actual_flow["updated_at"])==check_stamp(actual_job["updated_at"])==check_stamp(actual_job["finished_at"])==at
        flow.update(state=state,error_message=None if success else ERROR,updated_at=actual_flow["updated_at"])
        job.update(status=state,last_error=None if success else ERROR,result_json=value,
                   updated_at=actual_job["updated_at"],finished_at=actual_job["finished_at"])
        assert flow==actual_flow and job==actual_job
        assert before["workflow_events"]==[] and len(after["workflow_events"])==1
        event=dict(after["workflow_events"][0]);UUID(event.pop("id"));assert check_stamp(event.pop("created_at"))==at
        assert event=={"workflow_id":FLOW,"job_id":JOB,"kind":"workflow.succeeded" if success else "job.unknown","details":value}
        mutable.update(("pipeline_runs","operation_inbox","workflow_events"))
    assert set(delta)<=mutable,(c["name"],delta)
    return delta
PUBLISHING=("publishing",None,None)
PUBLISHED=("published",None,None)
FAILED=("failed","PUBLISH_FAILED","all publish targets failed")
PARTIAL=("publishing","PUBLISH_PARTIAL_FAILURE","one or more publish targets failed; retry only failed targets")
def cases():
    values=[]
    def add(name,**kw):
        obj=dict(name=name,expected=[BILI],outcomes={},request={"runtime":"legacy-fixture","auto_parent":PARENT},
            prior="active",finished=None,task_status="publishing",receipts=[receipt(RECEIPT)],other=[],
            new_state="published",expect="OK",batch_state="succeeded",task_result=PUBLISHED,parent_result=True)
        obj.update(kw);values.append(obj)
    add("success")
    add("runtime absent",request={"auto_parent":PARENT})
    add("no parent",request={},parent_result=False)
    add("active",new_state="submitting",batch_state="active",task_result=PUBLISHING,parent_result=False,prior="failed",finished=STAMP)
    add("failed",new_state="failed",batch_state="failed",task_result=FAILED)
    add("unknown",new_state="unknown",batch_state="failed",task_result=FAILED)
    add("unverified",new_state="submitted",receipts=[receipt(RECEIPT,response={"runtime":"rust","receipt_verified":False})],batch_state="failed",task_result=FAILED)
    add("verified string false no ids",new_state="submitted",receipts=[receipt(RECEIPT,response={"runtime":"rust","receipt_verified":"false"})],batch_state="failed",task_result=FAILED)
    add("submitted with id",new_state="submitted",receipts=[receipt(RECEIPT,response={"runtime":"rust","receipt_verified":False},external_id="fixture")])
    add("submitted with url",new_state="submitted",receipts=[receipt(RECEIPT,response={"runtime":"rust","receipt_verified":False},external_url="fixture")])
    add("submitted other runtime",new_state="submitted",receipts=[receipt(RECEIPT,response={"runtime":"fixture","receipt_verified":False})])
    add("partial",expected=[BILI,DOUYIN],receipts=[receipt(RECEIPT),receipt(RECEIPT2,"douyin","failed")],batch_state="partial_failed",task_result=PARTIAL)
    add("pending wins",expected=[BILI,DOUYIN],receipts=[receipt(RECEIPT),receipt(RECEIPT2,"douyin","submitting")],batch_state="active",task_result=PUBLISHING,parent_result=False)
    add("outcomes fallback",expected=[BILI,DOUYIN],outcomes={"douyin:default":{"state":"submitted"}})
    add("latest defeats fallback",expected=[BILI,DOUYIN],outcomes={"douyin:default":{"state":"published"}},
        receipts=[receipt(RECEIPT),receipt(RECEIPT2,"douyin","unknown")],batch_state="partial_failed",task_result=PARTIAL)
    add("latest updated first",receipts=[receipt(RECEIPT,updated=T0),receipt(RECEIPT2,state="failed",updated=T1)],batch_state="failed",task_result=FAILED)
    add("latest created tie",receipts=[receipt(RECEIPT,created=T0,updated=T1),receipt(RECEIPT2,state="failed",created=T1,updated=T1)],batch_state="failed",task_result=FAILED)
    add("latest id tie",receipts=[receipt(RECEIPT),receipt(RECEIPT2,state="failed")],batch_state="failed",task_result=FAILED)
    add("account exact",expected=[{"platform":"bilibili","account_id":ACCOUNT}],receipts=[receipt(RECEIPT,account=ACCOUNT)])
    add("literal account marker",expected=[{"platform":"bilibili","account_id":"literal"}],
        outcomes={"bilibili:literal":{"state":"published"}})
    add("wrong account type defaults",expected=[{"platform":"bilibili","account_id":42}])
    add("empty account defaults",expected=[{"platform":"bilibili","account_id":""}])
    add("wrong key type ignored",expected=[{"platform":"bilibili","key":42}])
    add("success refresh terminal",prior="failed",finished=STAMP)
    add("success retains prior finish",prior="succeeded",finished=STAMP)
    add("failure retains prior finish",new_state="failed",prior="succeeded",finished=STAMP,batch_state="failed",task_result=FAILED)
    add("cancel skips task not parent",task_status="canceled")
    add("superseded",other=[other(NEWER,[BILI],"failed",T1)],task_result=None,parent_result=False)
    add("same created newer id supersedes",other=[other(NEWER,[BILI],"failed",T0)],task_result=None,parent_result=False)
    add("older empty marker ignored",other=[other(OLDER,[],"failed",STAMP)])
    add("older distinct active",other=[other(OLDER,[DOUYIN],"active",STAMP)],task_result=PUBLISHING)
    add("older distinct failed",other=[other(OLDER,[DOUYIN],"failed",STAMP)],task_result=PARTIAL)
    add("older overlapping only ignored",other=[other(OLDER,[BILI],"failed",STAMP)])
    add("newer overlapping one current remains",expected=[BILI,DOUYIN],receipts=[receipt(RECEIPT),receipt(RECEIPT2,"douyin","published")],
        other=[other(NEWER,[BILI],"failed",T1)],task_result=PARTIAL)
    for name,expected_value,message in [
        ("not array",{},"publish batch expected_targets must be a list"),("empty",[],"publish batch target count outside 1..64"),
        ("invalid platform",[{"platform":"bad"}],"invalid original publish target platform"),
        ("wrong key",[{"platform":"bilibili","key":"wrong"}],"publish target key does not match its platform/account"),
        ("duplicate",[BILI,BILI],"duplicate publish target in batch")]:
        add(name,expected=expected_value,expect="CONFLICT:"+message)
    add("older malformed rolls back",other=[other(OLDER,[{"platform":"bad"}],"failed",STAMP)],
        expect="CONFLICT:invalid original publish target platform")
    add("bad parent rolls back",request={"auto_parent":{"workflow_id":"bad"}},expect="CONFLICT:invalid automatic batch parent identity")
    add("parent event rollback",forced=True,expect="DB_ERROR")
    add("native mixed held",request={"runtime":"rust-mixed-v1","auto_parent":PARENT},expect="HOLD")
    add("native auto held",request={"runtime":"rust-auto-bilibili-v1","auto_parent":PARENT},expect="HOLD")
    return values
def main():
    if not __debug__:raise RuntimeError("fixture requires Python assertions")
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    a=p.parse_args();bins=[a.rust.resolve(),a.c.resolve()]
    def hashes():
        for b,d in zip(bins,(a.rust_sha256,a.c_sha256)):
            assert b.is_file() and os.access(b,os.X_OK)
            with b.open("rb") as f:assert hashlib.file_digest(f,"sha256").hexdigest()==d
    hashes()
    with tempfile.TemporaryDirectory(prefix="vr-b65-parent-",dir="/tmp") as tmp:
        root=Path(tmp);env={"PATH":PATH,"HOME":str(root)};namespace_check(env,a.parent_netns)
        f=Fixture(root,env);marker=secrets.token_hex(16)
        try:
            f.init()
            f.sql(f"CREATE TABLE vr_b65_parent_fixture(marker text PRIMARY KEY);INSERT INTO vr_b65_parent_fixture VALUES('{marker}')")
            # Existing sentinel must never change; no dispatcher is started.
            f.sql("INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status) VALUES('20000000-0000-4000-8000-000000000099','fixture','fixture','fixture','fixture','fixture:b66','pending')")
            count=0
            for c in cases():
                outcomes=[]
                for i,binary in enumerate(bins):
                    fixture(f,c)
                    if c.get("forced"):f.sql("ALTER TABLE workflow_events ADD CONSTRAINT vr_b66_fail CHECK(kind<>'workflow.succeeded')")
                    try:
                        old=snapshot(f);actual=run(binary,i==0,f,marker,a.parent_netns,c);after=snapshot(f)
                        assert actual==c["expect"],("rust" if i==0 else "c",c["name"],actual,c["expect"])
                        outcomes.append(expected(old,after,c))
                        if c["name"]=="success":
                            assert run(binary,i==0,f,marker,a.parent_netns,c)=="OK",("rust" if i==0 else "c","replay")
                            replay=snapshot(f)
                            delta=normalized_delta(after,replay)
                            assert set(delta)<= {"tasks","publish_batches"}
                            for changes in delta.values():
                                for _,fields in changes:assert set(fields)=={"updated_at"}
                    finally:
                        if c.get("forced"):f.sql("ALTER TABLE workflow_events DROP CONSTRAINT vr_b66_fail")
                assert outcomes[0]==outcomes[1],c["name"]
                count+=1
            for i,binary in enumerate(bins):
                c=cases()[0];fixture(f,c);old=snapshot(f)
                with ThreadPoolExecutor(max_workers=2) as pool:
                    result=list(pool.map(lambda _:run(binary,i==0,f,marker,a.parent_netns,c),range(2)))
                assert result==["OK","OK"]
                after=snapshot(f)
                assert len(after["workflow_events"])==1 and old["outbox_events"]==after["outbox_events"]
                assert get(after,"publish_batches",BATCH)["state"]=="succeeded"
                assert get(after,"tasks",TASK)["status"]=="published"
                assert get(after,"pipeline_runs",FLOW)["state"]==get(after,"operation_inbox",JOB)["status"]=="succeeded"
            print(f"B66_INERT_RECONCILE exact_pairs={count} concurrent_pairs=1; native events held",flush=True)
        finally:
            try:f.close()
            finally:hashes()
        print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
