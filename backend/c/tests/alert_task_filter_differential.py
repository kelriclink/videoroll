#!/usr/bin/env python3
"""Actual GET operations alert task filter and UTC date projection parity.
Synthetic durable alerts only; no report, scanner, transition or service
activation; no externally sourced data. Extended dates are explicit holds.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlencode
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace, assert_trace
from youtube_cached_receipt_differential import start_traced

PATH="/api/v1/operations/alerts"
TASK="abcdefab-cdef-4abc-8def-abcdefabcdef"
OTHER="abbbbbbb-cdef-4abc-8def-abcdefabcdef"
BOUNDARY="accccccc-cdef-4abc-8def-abcdefabcdef"
HOLD="addddddd-cdef-4abc-8def-abcdefabcdef"
OPAQUE="2026-01-04T05:00:00.001000+05:00"
INTERNAL=(500,{"detail":"internal server error"})

def js(v):
    return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"

def snapshot():
    return json.loads(f.sql("SELECT coalesce(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM alert_events a"))

def seed(details,status,last,*,first="2026-01-01T00:00:00Z",ack=None,resolved=None):
    ident=str(uuid4())
    stamp=lambda v:f.literal(v) if v is not None else "NULL"
    f.sql(f"""INSERT INTO alert_events(id,fingerprint,source,severity,status,title,message,details_json,
      occurrence_count,first_seen_at,last_seen_at,acknowledged_at,resolved_at)
      VALUES('{ident}','fixture-{ident}','fixture','warning',{f.literal(status)},'Synthetic workflow event',
      'fixture only',{js(details)},3,{stamp(first)},{stamp(last)},{stamp(ack)},{stamp(resolved)})""")
    return ident

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-alert-task-filter-") as tmp:
        root=Path(tmp)
        try:
            db=init(root)
            detail={"task_id":TASK,"opaque_date":OPAQUE,"synthetic":{"value":"unchanged"}}
            a=seed(detail,"open","2026-01-04T05:00:00.001+05:00",first="0001-01-01T00:00:00Z")
            b=seed(detail,"open","2026-01-04T00:00:00.001Z",first="2026-01-01T00:00:00.000001Z")
            d=seed(detail,"acknowledged","2026-01-03T08:00:00.010+08:00",ack="2026-01-03T08:00:00.123450+08:00")
            e=seed(detail,"resolved","2026-01-02T00:00:00Z",ack="2026-01-02T00:01:00Z",resolved="2026-01-02T00:02:00.123Z")
            # The original does not parse or normalize details_json->>'task_id';
            # only the query value is typed. No task-row existence requirement.
            upper=seed({"task_id":TASK.upper()},"open","2026-01-07T00:00:00Z")
            compact=seed({"task_id":TASK.replace("-","")},"open","2026-01-06T00:00:00Z")
            missing=seed({"event":"unassigned"},"open","2026-01-05T00:00:00Z")
            other=seed({"task_id":OTHER},"resolved","2026-01-08T00:00:00Z")
            edge=seed({"task_id":BOUNDARY},"resolved","9999-12-31T23:59:59.999999Z",first="9999-01-01T00:00:00Z")
            before=snapshot()
            rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            by_status={"all":sorted([a,b])+[d,e],"active":sorted([a,b])+[d],"open":sorted([a,b]),"acknowledged":[d],"resolved":[e]}
            forms=(TASK,TASK.upper(),TASK.replace("-",""),TASK.replace("-","").upper(),
                   "{"+TASK+"}","{"+TASK.upper()+"}","urn:uuid:"+TASK,"UrN:UuId:"+TASK.upper())
            count=0
            def pair(q,ids):
                nonlocal count
                path=PATH+("?"+urlencode(q) if q else "")
                x=f.request(rust[2],path);y=f.request(c[2],path)
                assert x==y and y[0]==200,(path,x,y)
                assert [r["id"] for r in y[1]]==ids,(path,y)
                assert snapshot()==before
                count+=1
                return y[1]
            for form in forms:
                for status,ids in by_status.items():
                    rows=pair({"task_id":form,"status":status},ids)
                    assert all(row["details"]==detail for row in rows)
                    pair({"task_id":form,"status":status,"limit":1},ids[:1])
                rows=pair({"task_id":form},by_status["all"])
                by_id={r["id"]:r for r in rows}
                assert by_id[a]["first_seen_at"]=="0001-01-01T00:00:00Z"
                assert by_id[b]["first_seen_at"]=="2026-01-01T00:00:00.000001Z"
                assert by_id[a]["last_seen_at"]==by_id[b]["last_seen_at"]=="2026-01-04T00:00:00.001Z"
                assert by_id[d]["last_seen_at"]=="2026-01-03T00:00:00.010Z"
                assert by_id[d]["acknowledged_at"]=="2026-01-03T00:00:00.123450Z"
                assert by_id[e]["resolved_at"]=="2026-01-02T00:02:00.123Z"
                assert by_id[a]["acknowledged_at"] is None and by_id[d]["resolved_at"] is None
            pair({},[edge,other,upper,compact,missing]+by_status["all"])
            # A long unrelated fragment must not erase the status default
            # or the task filter. Preserve first-match behavior on C;
            # duplicate-field parser parity is outside this narrow change.
            pair({"unknown":"x"*200,"task_id":TASK},by_status["all"])
            pair({"unknown":"x"*200,"status":"active","task_id":"urn:uuid:"+TASK},by_status["active"])
            pair({"statusx":"ignored","task_idx":"ignored","task_id":TASK},by_status["all"])
            # Malformed known values must never become an unfiltered result.
            for bad in ("","no-such-status","x"*100):
                path=PATH+"?"+urlencode({"status":bad,"task_id":TASK})
                x=f.request(rust[2],path);y=f.request(c[2],path)
                assert x[0]==y[0]==400 and x[1]==y[1]=={"detail":"invalid input: invalid alert status"},(bad,x,y)
            for bad in ("","not-a-uuid","x"*100):
                path=PATH+"?"+urlencode({"task_id":bad})
                y=f.request(c[2],path)
                assert y==(400,{"detail":"invalid task_id"}),(bad,y)
            assert snapshot()==before
            pair({"task_id":"ffffffff-ffff-ffff-ffff-ffffffffffff"},[])
            pair({"task_id":OTHER},[other])
            edge_row=pair({"task_id":BOUNDARY},[edge])[0]
            assert edge_row["last_seen_at"]=="9999-12-31T23:59:59.999999Z"
            # A valid extended Chrono year is outside the C formatter's
            # qualified four-digit range. Hold the selected page; do NOT
            # skip the row and refill, leak a false date, or affect other
            # task/status/limit selections.
            good=seed({"task_id":HOLD},"open","2026-01-10T00:00:00Z")
            extended=seed({"task_id":HOLD},"open","2026-01-09T00:00:00Z",first="10000-01-01T00:00:00Z")
            before=snapshot()
            pair({"task_id":HOLD,"limit":1},[good])
            pair({"task_id":TASK},by_status["all"])
            path=PATH+"?"+urlencode({"task_id":HOLD})
            x=f.request(rust[2],path);y=f.request(c[2],path)
            assert x[0]==200 and [r["id"] for r in x[1]]==[good,extended] and y==INTERNAL,(x,y)
            assert snapshot()==before
            # Invalid nonfinite timestamp can panic on the Rust SQLx Chrono
            # decode path. Exercise only the C safe refusal, not that crash.
            seed({"task_id":HOLD},"open","2026-01-08T00:00:00Z",ack="infinity")
            before=snapshot()
            assert f.request(c[2],path)==INTERNAL
            pair({"task_id":HOLD,"limit":1},[good])
            pair({"task_id":TASK},by_status["all"])
            print("PASS",count,"actual strict alert DTOs incl canonical/compact/braced/URN, filters/order/limit, UTC AutoSi/opaque details and selected date holds",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3])
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3])
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)

if __name__=="__main__":
    main()
