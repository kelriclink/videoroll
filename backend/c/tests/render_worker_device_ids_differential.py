#!/usr/bin/env python3
"""Actual GET render worker structural membership, both engines.
Only nonnumeric composite ID qualification changes; scalar and numeric
containing composite semantics and worker-update response remain untouched.
Synthetic durable rows, no heartbeat, telemetry, credential or render work.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace, assert_trace
from youtube_cached_receipt_differential import start_traced


def js(value):
    return f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb"


def snapshot():
    return json.loads(f.sql("SELECT coalesce(jsonb_agg(to_jsonb(w)-'credential_hash' ORDER BY id),'[]') FROM render_workers w"))


def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    with tempfile.TemporaryDirectory(prefix="vr-worker-device-ids-") as tmp:
        root=Path(tmp)
        try:
            db=init(root)
            for engine in ("python","rust-v2"):
                expected={}
                def seed(devices,disabled,*,resources=None,labels=None):
                    ident=str(uuid4());n=len(expected)+1
                    if resources is None:resources={"devices":devices,"fixture":"opaque"}
                    if labels is None:labels={"disabled_render_device_ids":disabled,"fixture":"opaque"}
                    f.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,last_seen_at,resources,labels,
                        runtime_engine,max_concurrency,active_jobs) VALUES('{ident}','fixture-{ident}','Synthetic GPU','linux',
                        '2099-01-01T00:00:{n:02}.123450Z',{js(resources)},{js(labels)},'{engine}',4,1)""")
                    expected[ident]=(resources,labels)
                    return ident
                objects=[
                    {"case":"subset-object","id":{"gpu":"0"},"status":"busy","enabled":False},
                    {"case":"exact-object","id":{"vendor":"x","gpu":"0"},"status":"busy"},
                    {"case":"nested-subset","id":{"gpu":{"vendor":"x"}}},
                    {"case":"nested-exact","id":{"gpu":{"vendor":"x","mode":True}}},
                    {"case":"reordered-array","id":["gpu0","gpu1"]},
                    {"case":"exact-array","id":["gpu1","gpu0"]},
                    {"case":"duplicate-array","id":["dup","dup"]},
                    {"case":"single-array","id":["dup"]},
                    {"case":"subset-array","id":["gpu1"]},
                    {"case":"nested-array-subset","id":[{"gpu":"x"}]},
                    {"case":"nested-array-exact","id":[{"gpu":"x","vendor":"v"}]},
                    {"case":"empty-object","id":{}},
                    {"case":"empty-array","id":[]},
                    {"case":"scalar-dis","id":"gpu0"},
                    {"case":"scalar-on","id":"gpu"},
                    {"case":"null-id","id":None},
                    {"case":"missing-id","status":None},
                    {"case":"bool-id","id":False},
                    {"case":"integer-id","id":7},
                    {"case":"numeric-exact-composite","id":{"gpu":7}},
                    None, "nonobject", [True], 9
                ]
                disabled=[{"gpu":"0","vendor":"x"},{"gpu":{"mode":True,"vendor":"x"}},["gpu1","gpu0"],
                          ["dup"],[{"gpu":"x","vendor":"v"}],"gpu0",None,False,7,{"gpu":7}]
                principal=seed(objects,disabled)
                empty=seed([{"id":[]},{"id":{}},{"id":[None]},{"id":{"a":None}}],[[],{}])
                invalid=seed([{"id":{}},{"id":"x"},{"status":None}],"not-an-array")
                plain=seed(None,None,resources=["opaque"],labels=["opaque"])
                before=snapshot();instances=[]
                old_env=f.env_for
                try:
                    f.env_for=lambda root,db:dict(old_env(root,db),VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE="true" if engine=="rust-v2" else "false")
                    for binary,label in ((f.RUST,"rust"),(f.C,"c")):
                        instances.append(start_traced(binary,root,db,engine+"-"+label))
                    x,y=[f.request(inst[2],"/api/v1/render-management/workers") for inst in instances]
                    assert x==y and y[0]==200,(engine,x,y)
                    assert [w["id"] for w in y[1]]==list(reversed(expected)),y
                    by_id={w["id"]:w for w in y[1]}
                    for w in y[1]:
                        assert not w["credential_active"] and not w["stale"] and w["seconds_since_heartbeat"]==0
                        assert w["active_jobs"]==(0 if engine=="rust-v2" else 1)
                        assert w["available_slots"]==(4 if engine=="rust-v2" else 3)
                        assert w["effective_capacity"]==4
                        assert w["device_count"]==w["detected_capacity"]==len(w["resources"]["devices"])
                        assert w["labels"]==expected[w["id"]][1]
                    dev=by_id[principal]["resources"]["devices"]
                    assert [d["case"] for d in dev]==[o["case"] for o in objects if isinstance(o,dict)]
                    exact_disabled={"exact-object","nested-exact","exact-array","single-array","nested-array-exact",
                                    "scalar-dis","null-id","bool-id","integer-id","numeric-exact-composite"}
                    for original,projected in zip(objects,dev):
                        is_disabled=projected["case"] in exact_disabled
                        assert projected==dict(original,enabled=not is_disabled,
                            status="disabled" if is_disabled else original.get("status","idle")),projected
                    assert [d["enabled"] for d in by_id[empty]["resources"]["devices"]]==[False,False,True,True]
                    assert all(d["enabled"] for d in by_id[invalid]["resources"]["devices"])
                    assert by_id[plain]["resources"]=={"devices":[]}
                    assert snapshot()==before
                    print("PASS",engine,len(dev),"actual worker device projections, exact nested/order/duplicate/empty and scalar controls",flush=True)
                    # Explicitly prove numeric-containing composite IDs are
                    # NOT qualified by the new path, including deeply nested
                    # numbers. Existing subset behavior remains a known hold.
                    residual=seed([{"id":{"gpu":{"index":1}}},{"id":[["x",2]]}],
                                  [{"gpu":{"index":1,"vendor":"x"}},[["x",2,"y"]]])
                    before_residual=snapshot()
                    rx,cy=[f.request(inst[2],"/api/v1/render-management/workers") for inst in instances]
                    assert rx[0]==cy[0]==200
                    assert rx[1][1:]==cy[1][1:]==y[1]
                    assert rx[1][0]["id"]==cy[1][0]["id"]==residual
                    rdev=rx[1][0]["resources"]["devices"];cdev=cy[1][0]["resources"]["devices"]
                    assert all(d["enabled"] and d["status"]=="idle" for d in rdev),rdev
                    assert cdev==[dict(d,enabled=False,status="disabled") for d in rdev],cdev
                    assert snapshot()==before_residual
                    print("HOLD",engine,"numeric-containing composite subset behavior retained",flush=True)
                finally:
                    f.env_for=old_env
                    try:
                        if len(instances)>1:stop_trace(instances[1]);assert_trace(instances[1][3])
                    finally:
                        if instances:stop_trace(instances[0]);assert_trace(instances[0][3])
        finally:
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)


if __name__=="__main__":
    main()
