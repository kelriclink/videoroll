#!/usr/bin/env python3
"""Actual read-only Rust/C knowledge list wire DTO in isolated PG18.
Only synthetic fixture seeding; never invokes DELETE, rebuild or other writes.
"""
import json
import math
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlencode
from uuid import uuid4

import source_recovery_differential as f
import subtitle_dictionary_differential as read

P="/subtitle/knowledge/items"
PUBLIC={"id","item_type","term","translation","target_lang","domain","aliases","title","content",
        "description","sources","confidence","status","created_by","usage_count","embedding_model",
        "last_verified_at","created_at","updated_at"}


def snapshot():
    return f.sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),"
        "(SELECT count(*) FROM ai_usage_events),"
        "(SELECT count(*) FROM tasks),"
        "(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s))::text)")


def seed_baseline():
    k1,k2,k3=[str(uuid4()) for _ in range(3)]
    f.sql(f"""INSERT INTO translation_knowledge_items
      (id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,
       description,sources,confidence,status,created_by,usage_count,embedding,embedding_model,
       embedding_text_hash,last_verified_at,created_at,updated_at)
      VALUES
      ('{k1}','term','PCB trace','fixture-hidden-normalized','走线','zh','electronics',
       '["Trace","走线"]','','','Printed circuit board',
       '[{{"source":"fixture","created_at":"opaque-not-a-timestamp"}}]',
       .9,'approved','dictionary_import',4,'[1,2,3]','fixture-model','fixture-hidden-hash',
       '2026-01-01T05:30:00.123+05:30','2026-01-01T00:00:00Z','2026-01-03T00:00:00.000999Z'),
      ('{k2}','document','','','', 'zh','mechanical',
       '{{"legacy":"bad"}}','Bearing','Ball bearing and PCB housing','Mechanics',
       '"legacy-source"',.8,'pending','manual',1,NULL,'','','2026-01-02T05:30:00.123456+05:30',
       '2026-01-02T00:00:00.123Z','2026-01-03T00:00:00.001Z'),
      ('{k3}','term','resistor','resistor','电阻','zh','electronics',
       'null','','','An electrical component','[]',.99,'rejected','manual',0,
       NULL,'','',NULL,'2026-01-01T00:00:00Z','2026-01-02T00:00:00Z')""")
    return k1,k2,k3


def pair(instances,prefix,headers,ri,ci,params,before):
    path=P+("?" + urlencode(params) if params else "")
    a,b=[read.call(instances[i][2],prefix+path,headers) for i in (ri,ci)]
    assert a[0]==b[0]==200 and read.wire_equal(a[1],b[1]),(path,a,b)
    assert all(set(row)==PUBLIC for row in a[1]),a
    assert all(type(row["confidence"]) in (float,type(None)) for row in a[1]),a
    assert all(isinstance(row["aliases"],list) and isinstance(row["sources"],list) for row in a[1]),a
    assert snapshot()==before
    return a[1]


def baseline(instances,ids):
    k1,k2,k3=ids
    filters=[{},{"item_type":"term"},{"item_type":" term "},{"status":"approved"},
             {"status":" pending "},{"q":"PCB"},{"q":"  PCB  "},{"q":"　走线　"},
             {"q":"Bearing"},{"q":"electrical component"},{"q":"electronics"},
             {"domain":" electronics　"},{"domain":"%nic%"},
             {"item_type":"term","domain":"electronics","status":"rejected"},
             {"q":"notfound"},{"item":k1},{"item_type":"","status":"","q":"","domain":""},
             {"q":"　"},{"limit":1,"offset":1},{"limit":0,"offset":-1},
             {"limit":999},{"offset":999}]
    before=snapshot()
    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
        for q in filters:
            items=pair(instances,prefix,headers,ri,ci,q,before)
            if q=={}:
                assert [x["id"] for x in items]==[k2,k1,k3]
                by_id={x["id"]:x for x in items}
                assert by_id[k1]["created_at"]=="2026-01-01T00:00:00Z"
                assert by_id[k1]["updated_at"]=="2026-01-03T00:00:00.000999Z"
                assert by_id[k1]["last_verified_at"]=="2026-01-01T00:00:00.123Z"
                assert by_id[k1]["sources"][0]["created_at"]=="opaque-not-a-timestamp"
                assert by_id[k2]["aliases"]==by_id[k2]["sources"]==[]
                assert by_id[k2]["last_verified_at"]=="2026-01-02T00:00:00.123456Z"
                assert by_id[k3]["last_verified_at"] is None
            if q=={"item_type":" term "}:assert items==[]
        for q in ("limit=nope","offset=nope"):
            assert all(read.call(instances[i][2],prefix+P+"?"+q,headers)[0]==400 for i in (ri,ci))
        assert all(read.call(instances[i][2],prefix+P,{})[0]==401 for i in (ri,ci))
        if not prefix:
            assert all(read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403 for i in (ri,ci))
    assert snapshot()==before
    print("PASS 22 actual read-only legacy filter/limit/order/normalization pairs per entry, exact public field/types and auth",flush=True)


def wire_cases(instances):
    opaque=[{"created_at":"opaque date","updated_at":"+00:00 legacy","confidence":0,"nested":[1,2]}]
    rows=[
        ("zero","0",0.0,"2026-02-01T00:00:00Z","NULL"),
        ("one","1",1.0,"2026-02-02T00:00:00.120000Z","'2026-03-01T00:00:00.010000Z'"),
        ("negative-zero","'-0'::float8",-0.0,"2026-02-03T00:00:00.123450+08:00","NULL"),
        ("decimal","0.125",0.125,"2026-02-04T00:00:00.000001Z","'2026-03-04T01:02:03.123456+01:00'"),
        ("tiny-normal","0.000001",0.000001,"2026-02-05T00:00:00.001000-05:00","NULL"),
        ("integer-float","42",42.0,"2026-02-06T00:00:00.000010Z","NULL"),
        ("nan","'NaN'::float8",None,"2026-02-07T00:00:00Z","NULL"),
        ("infinity","'Infinity'::float8",None,"2026-02-08T00:00:00Z","NULL"),
        ("negative-infinity","'-Infinity'::float8",None,"2026-02-09T00:00:00Z","NULL")]
    values=[]
    for tag,confidence,_,updated,last in rows:
        term="wire-confidence-"+tag
        values.append(f"('{uuid4()}','term','{term}','fixture-hidden','wire','zh','wire-confidence',"
            f"{f.literal(json.dumps(opaque))}::jsonb,{f.literal(json.dumps(opaque))}::jsonb,"
            f"{confidence},'approved','manual',0,'[1,2,3]','fixture-model','fixture-hidden-hash',"
            f"{last},'2026-01-01T00:00:00.123456+08:00','{updated}')")
    f.sql("INSERT INTO translation_knowledge_items"
          "(id,item_type,term,normalized_term,translation,target_lang,domain,aliases,sources,confidence,"
          "status,created_by,usage_count,embedding,embedding_model,embedding_text_hash,last_verified_at,created_at,updated_at)"
          " VALUES "+",".join(values))
    before=snapshot()
    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
        items=pair(instances,prefix,headers,ri,ci,{"domain":"wire-confidence"},before)
        assert [e["term"] for e in items]==["wire-confidence-"+tag for tag,_,_,_,_ in reversed(rows)]
        for item,(tag,_,expected,_,_) in zip(items,reversed(rows)):
            assert read.wire_equal(item["confidence"],expected),(tag,item,expected)
            assert item["aliases"]==item["sources"]==opaque
            assert item["created_at"]=="2025-12-31T16:00:00.123456Z"
        by_tag={e["term"].removeprefix("wire-confidence-"):e for e in items}
        assert math.copysign(1,by_tag["negative-zero"]["confidence"])==-1
        expected_dates={"zero":"2026-02-01T00:00:00Z","one":"2026-02-02T00:00:00.120Z",
            "negative-zero":"2026-02-02T16:00:00.123450Z","decimal":"2026-02-04T00:00:00.000001Z",
            "tiny-normal":"2026-02-05T05:00:00.001Z","integer-float":"2026-02-06T00:00:00.000010Z"}
        for tag,date in expected_dates.items():assert by_tag[tag]["updated_at"]==date
        assert by_tag["zero"]["last_verified_at"] is None
        assert by_tag["one"]["last_verified_at"]=="2026-03-01T00:00:00.010Z"
        assert by_tag["decimal"]["last_verified_at"]=="2026-03-04T00:02:03.123456Z"
        assert pair(instances,prefix,headers,ri,ci,{"domain":"wire-confidence","limit":2,"offset":1},before)==items[1:3]
    print("PASS exact ordinary confidence float/null including -0, Chrono all three date fields, opaque metadata, public shape and pagination",flush=True)

    # C-only conservative guard cases: do not ask original Chrono to
    # decode invalid dates or claim equivalence for unqualified extremes.
    for tag,confidence,created,updated,last in (
        ("created-year","0","10000-01-01 00:00:00+00","2026-01-01Z","NULL"),
        ("updated-infinity","0","2026-01-01Z","infinity","NULL"),
        ("verified-infinity","0","2026-01-01Z","2026-01-01Z","'infinity'"),
        ("high-confidence","'1.2e308'::float8","2026-01-01Z","2026-01-01Z","NULL"),
        ("tiny-confidence","'1e-309'::float8","2026-01-01Z","2026-01-01Z","NULL")):
        term="wire-held-"+tag
        f.sql("INSERT INTO translation_knowledge_items(id,item_type,term,confidence,created_at,updated_at,last_verified_at)"
              f" VALUES('{uuid4()}','term','{term}',{confidence},'{created}','{updated}',{last})")
    before=snapshot()
    for ci,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
        for tag in ("created-year","updated-infinity","verified-infinity","high-confidence","tiny-confidence"):
            assert read.call(instances[ci][2],prefix+P+"?q=wire-held-"+tag,headers)[0]==500
        status,items=read.call(instances[ci][2],prefix+P+"?domain=wire-confidence",headers)
        assert status==200 and len(items)==len(rows)
        assert snapshot()==before
    print("PASS five C-only selected-row qualification holds per entry; filtered valid rows unaffected",flush=True)


def main():
    instances=[]
    try:
        db=f.initialize()
        ids=seed_baseline()
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-read-wire-") as tmp:
            for i,binary in enumerate((f.RUST,f.C)):
                root=Path(tmp)/str(i);root.mkdir()
                instances.append(f.start(binary,root,db));instances.append(read.service(binary,root,db))
            baseline(instances,ids);wire_cases(instances)
    finally:
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],
                                   check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
