#!/usr/bin/env python3
"""Actual publish_jobs GET native legacy multipart receipt parity.
Synthetic persisted rows only, no platform calls, credential/model/media work.
"""
import argparse
from datetime import datetime,timedelta,timezone
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import state,stop_trace,assert_trace
from youtube_cached_receipt_differential import start_traced

MULTIPART={"state":"published","retry_supported":False}

def js(v):return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-publish-job-parts-") as tmp:
        root=Path(tmp)
        try:
            db=init(root);rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            t=str(uuid4())
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','rendered','rust')")
            epoch=datetime(2026,1,1,tzinfo=timezone.utc)
            expected={};expected_state={}
            def stamp(i):return (epoch+timedelta(seconds=i,microseconds=123456)).isoformat()
            def native(result,auto,*,job_state="succeeded",visible_state="published",append=None):
                w,j,d=map(str,(uuid4(),uuid4(),uuid4()))
                n=len(expected)+1;date=stamp(n)
                f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',{n},'succeeded','publish');
                  INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,generation,status,result_json,created_at,updated_at)
                    VALUES('{j}','fixture:{j}','rust-v2','{w}','{t}','publish',{n},'{job_state}',{js(result) if result is not None else 'NULL'},{f.literal(date)},{f.literal(date)})""")
                if append:
                    title="已有追加回执";error="synthetic prior failure" if append=="failed" else None
                    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,generation,status,result_json)
                    VALUES('{d}','fixture:{d}','rust-v2','{w}','{t}','dubbing',{n},'succeeded','{{}}');
                    UPDATE operation_inbox SET p2_dubbing_job_id='{d}',p2_aid=1,p2_output_video_key='synthetic/output.mp4',
                    p2_title={f.literal(title)},p2_state='{append}',p2_attempt=1,p2_created_at=now(),
                    p2_last_error={f.literal(error) if error else 'NULL'},p2_uploaded_cid=789 WHERE id='{j}'""")
                    auto={"state":append,"title":title,"error":error,"dub_job_id":d,"cid":789,"retry_supported":append=="failed"}
                expected[j]=auto;expected_state[j]=visible_state
                return j
            base={"native_bilibili":True,"confirmed":True,"bvid":"BVfixture","aid":1234}
            for value,auto in ((0,None),(1,None),(2,MULTIPART),(10,MULTIPART),(-2,None),(2.0,None),(2.5,None),
                              ("2",None),(True,None),(None,None),(9223372036854775807,MULTIPART),
                              (9223372036854775808,None),(18446744073709551615,None),
                              (18446744073709551616,None),(1e20,None)):
                native({**base,"parts":value},auto)
            native(base,None)
            native(None,None,job_state="succeeded",visible_state="failed")
            native({**base,"parts":9223372036854775808},None,append="failed")
            native({**base,"parts":None},None,append="published")
            native({**base,"parts":2},None,append="failed")
            native({"confirmed":True,"external_id":"receipt-external","platform":"douyin","parts":2},MULTIPART)
            native({"confirmed":True,"bvid":None,"external_id":"receipt-external","parts":2},MULTIPART,visible_state="failed")
            native({"confirmed":True,"bvid":"short","external_id":"receipt-external","parts":1},None,visible_state="failed")
            native({"confirmed":False,"parts":2},MULTIPART,job_state="running",visible_state="submitting")
            native({"confirmed":False,"parts":1},None,job_state="pending",visible_state="pending")
            native({**base,"parts":2,"submitted_meta":{"tags":None},"activity":{"submitted_tags":["other"]}},MULTIPART)
            native({**base,"parts":2,"activity":{"submitted_tags":["fallback"]}},MULTIPART)
            # Historical native SAU sidecar continues to be appended after
            # native publish entries, with independent limit and DTO.
            social,account=map(str,(uuid4(),uuid4()))
            f.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,stage,generation,
             sau_platform,sau_account_id,sau_video_key,sau_fingerprint,status,attempt_count,max_attempts,
             sau_dispatched_at,finished_at,created_at,updated_at)
             VALUES('{social}','fixture:{social}','rust-v2','{t}','sau_publish',0,
             'douyin','{account}','fixture.mp4','fixture','published',1,1,
             '2026-01-01T00:00:00Z','2026-01-01T00:00:00Z','2026-01-01T00:00:00Z','2026-01-01T00:00:00Z')""")
            before=state(t)
            for suffix,limit in (("?limit=500",500),("?limit=1",1),("?limit=20",20)):
                path=f"/api/v1/tasks/{t}/publish_jobs"+suffix
                x=f.request(rust[2],path);y=f.request(c[2],path)
                assert x==y and y[0]==200,(suffix,x,y)
                assert [row["id"] for row in y[1]]==list(reversed(expected))[:limit]+[social]
                for row in y[1][:-1]:
                    assert row["auto_dub_p2"]==expected[row["id"]] and row["state"]==expected_state[row["id"]],row
                assert y[1][-1]["id"]==social and "auto_dub_p2" not in y[1][-1]
                assert state(t)==before
            # Mixed durable target branch must not acquire a synthetic P2
            # fallback from unrelated native stage or response JSON.
            mixed,batch,job=map(str,(uuid4(),uuid4(),uuid4()))
            f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status) VALUES('{mixed}','local','own','created');
              INSERT INTO publish_batches(id,task_id,state,request_json) VALUES('{batch}','{mixed}','succeeded','{{"runtime":"rust-mixed-v1"}}');
              INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,response_json)
                VALUES('{job}','{mixed}','{batch}','bilibili','published','{{"parts":2}}')""")
            m_before=state(mixed);path=f"/api/v1/tasks/{mixed}/publish_jobs"
            x=f.request(rust[2],path);y=f.request(c[2],path)
            assert x==y and y[0]==200 and len(y[1])==1 and y[1][0]["id"]==job and "auto_dub_p2" not in y[1][0]
            assert state(mixed)==m_before
            print("PASS",len(expected),"actual native publish DTOs incl signed parts bounds, actual append precedence, confirmed/status/tags; sidecar/mixed/limits unchanged",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3])
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3])
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
