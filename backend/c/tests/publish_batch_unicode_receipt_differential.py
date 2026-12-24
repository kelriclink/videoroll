#!/usr/bin/env python3
"""Actual successful publish batch GET DTO parity on Rust Unicode str::trim.
Synthetic receipts only; no platform request, account credentials or mutation.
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

# Unicode White_Space, not Python str.isspace (which includes extra controls).
SPACES=[chr(x) for x in (*range(0x09,0x0E),0x20,0x85,0xA0,0x1680,*range(0x2000,0x200B),0x2028,0x2029,0x202F,0x205F,0x3000)]
NOT_SPACES=[chr(x) for x in (0x1C,0x1D,0x1E,0x1F,0x180E,0x200B,0x2060,0xFEFF)]
assert len(SPACES)==25

def js(v):return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-publish-batch-unicode-") as tmp:
        root=Path(tmp)
        try:
            db=init(root);rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            task=str(uuid4())
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','rendered','rust')")
            expected={}
            BASE={"legacy:preserve":{"state":"old","detail":"do not touch"},"bilibili:default":{"state":"old"}}
            epoch=datetime(2026,1,1,tzinfo=timezone.utc)
            def stamp(i):return (epoch+timedelta(seconds=i,microseconds=123456)).isoformat()
            def job(batch,response,detail,*,platform="bilibili",account=None,prior=False):
                ident=str(uuid4());key=platform+":"+(account or "default")
                date=stamp(0 if prior else 1)
                account_sql=f.literal(account) if account else "NULL"
                f.sql(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,state,response_json,created_at,updated_at)
                  VALUES('{ident}','{task}','{batch}','{platform}',{account_sql},'failed',{js(response)},{f.literal(date)},{f.literal(date)})""")
                if not prior:expected[batch][key]={"state":"failed","detail":detail,"job_id":ident}
                return ident
            def batch(response,detail,*,base=None,platform="bilibili",account=None):
                ident=str(uuid4());date=stamp(len(expected)+1)
                stored=BASE if base is None else base
                expected[ident]=dict(stored) if isinstance(stored,dict) else {}
                targets=[{"platform":platform,"account_id":account}]
                f.sql(f"""INSERT INTO publish_batches(id,task_id,state,expected_targets,outcomes_json,created_at,updated_at)
                  VALUES('{ident}','{task}','failed',{js(targets)},{js(stored)},{f.literal(date)},{f.literal(date)})""")
                job(ident,response,detail,platform=platform,account=account)
                return ident
            for space in SPACES:
                batch({"error":space+"真实错误"+space,"message":"fallback","detail":"ignored",
                       "code":space+"0"+space,"status_code":space+"403"+space,"v_voucher":space+"审核"+space},
                     "真实错误 (status_code=403, v_voucher=审核)")
                batch({"error":space,"message":space*2,"detail":space+"可用原因"+space,
                       "code":space+"-1"+space,"status_code":space,"v_voucher":0},
                     "可用原因 (code=-1)")
            whole="".join(SPACES)
            batch({"error":whole+" 甲"+whole+"乙 "+whole,"code":whole+"401"+whole},"甲"+whole+"乙 (code=401)")
            for char in NOT_SPACES:
                batch({"error":char,"message":"ignored","code":char},""+char+" (code="+char+")")
            batch({"error":whole,"message":whole,"detail":whole,"code":"401"},None)
            batch({"error":123,"message":whole+"消息"+whole,"detail":"ignored","code":-401,"status_code":0,"v_voucher":True},"消息 (code=-401)")
            batch({"error":"失败","code":{"ignore":1},"status_code":[],"v_voucher":None},"失败")
            batch({"error":"失败","code":18446744073709551615},"失败 (code=18446744073709551615)")
            batch({"error":"失败","code":"00","status_code":"0.0","v_voucher":0},"失败 (code=00, status_code=0.0)")
            batch(["not-an-object"],None,base=[])
            for n in (499,500,501):
                text=("中😀"*251)[:n]
                result=text if len(text)<=500 else text[:499]+"…"
                batch({"error":whole+text+whole},result)
            text="中"*497;summary=text+" (code=1)"
            batch({"error":whole+text+whole,"code":whole+"1"+whole},summary[:499]+"…")
            # Per-account key and latest-job override, base unrelated outcome
            # preserved; earlier failed receipt must not replace newest.
            multi=batch({"message":"新错误"},"新错误")
            job(multi,{"error":"旧错误"},"ignored",prior=True)
            first,second=str(uuid4()),str(uuid4())
            job(multi,{"error":"错误甲"},"错误甲",platform="douyin",account=first)
            job(multi,{"error":"错误乙"},"错误乙",platform="douyin",account=second)
            assert len(expected)<100
            before=state(task)
            for suffix,limit in (("?limit=100",100),("",20),("?limit=1",1)):
                path=f"/api/v1/tasks/{task}/publish_batches"+suffix
                x=f.request(rust[2],path);y=f.request(c[2],path)
                assert x==y and x[0]==200,(suffix,x,y)
                assert [row["id"] for row in y[1]]==list(reversed(expected))[:limit]
                assert all(row["outcomes"]==expected[row["id"]] for row in y[1]),suffix
                assert state(task)==before
            # A successful no-batch read remains an empty array.
            empty=str(uuid4());f.sql(f"INSERT INTO tasks(id,source_type,source_license,status) VALUES('{empty}','local','own','created')")
            path=f"/api/v1/tasks/{empty}/publish_batches"
            assert f.request(rust[2],path)==f.request(c[2],path)==(200,[])
            print("PASS",len(expected),"actual successful batch DTOs, all 25 Rust White_Space characters, Unicode nonspace/summary truncation/latest outcomes and limits",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3])
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3])
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
