#!/usr/bin/env python3
"""Actual synthetic populated AI usage GET; no live model, billing or writes."""
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import UUID

import source_recovery_differential as fixture
from read_precision_differential import request
from subtitle_dictionary_differential import wire_equal

PATH="/operations/ai-usage"
KEY="ai.usage.pricing"
INTERNAL={"detail":"internal server error"}
def snapshot():
    return fixture.sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM ai_usage_events a),"
        "(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),"
        "(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t))::text)")

def add(row_id,provider,model,success,status,input_tokens,output_tokens,micros,created,task_id=None):
    def val(v):
        if v is None:return "NULL"
        if isinstance(v,bool):return str(v).lower()
        if isinstance(v,int):return str(v)
        return fixture.literal(v)
    values=[str(UUID(int=row_id)),task_id,provider,model,"fixture-operation",success,status,
        input_tokens,output_tokens,input_tokens+output_tokens,17,micros,
        None if success else "FixtureError",None if success else "fixture-only failure",created]
    fixture.sql("INSERT INTO ai_usage_events(id,task_id,provider,model,operation,success,status_code,"
        "input_tokens,output_tokens,total_tokens,latency_ms,estimated_cost_microusd,error_type,error_message,created_at) "
        "VALUES("+",".join(val(v) for v in values)+")")

def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ai-usage-wire-") as tmp:
            for i,binary in enumerate((fixture.RUST,fixture.C)):
                root=Path(tmp)/str(i);root.mkdir()
                instances.append(fixture.start(binary,root,db))
            def compare(suffix="",expected=200,authenticated=True):
                before=snapshot()
                a,b=[request(x[2],PATH+suffix,authenticated=authenticated) for x in instances]
                assert a[:2]==b[:2] and a[0]==expected and wire_equal(a[2],b[2]),(suffix,a,b)
                assert before==snapshot()
                return a[2]
            empty=compare()
            assert empty["estimated_cost_usd"] is None and empty["recent"]==empty["by_model"]==[]
            # Existing query/auth rejection text is outside the success DTO
            # scope; retain and explicitly assert the original two messages.
            for suffix in ("?hours=0","?recent_limit=201"):
                before=snapshot()
                a,b=[request(x[2],PATH+suffix) for x in instances]
                assert a==(
                    400,"application/json",{"detail":"invalid input: hours must be 1..2160 and recent_limit 1..200"}),a
                assert b==(
                    400,"application/json",{"detail":"hours must be 1..2160 and recent_limit 1..200"}),b
                assert before==snapshot()
            before=snapshot()
            a,b=[request(x[2],PATH,authenticated=False) for x in instances]
            assert a[0]==b[0]==401 and before==snapshot(),(a,b)
            prices={"models":{
                "half-even":{"input_per_million_usd":0.5,"output_per_million_usd":0.0},
                "Ä:fraction":{"input_per_million_usd":0.25,"output_per_million_usd":0.75},
                "fraction":{"input_per_million_usd":100,"output_per_million_usd":100},
                "free2":{"input_per_million_usd":0,"output_per_million_usd":0}
            }}
            fixture.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES('{KEY}',"
                f"{fixture.literal(json.dumps(prices,ensure_ascii=False))}::jsonb,7)")
            task=str(UUID(int=100))
            fixture.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)"
                f" VALUES('{task}','youtube','own','created','python')")
            base=(datetime.now(timezone.utc)-timedelta(minutes=10)).replace(microsecond=0)
            def date(delta=0,micro=0,offset=0):
                return (base+timedelta(seconds=delta,microseconds=micro)).astimezone(
                    timezone(timedelta(hours=offset))).isoformat()
            add(1,"z","free",True,200,1,2,0,date(),task)
            add(2,"A","whole",True,200,10,10,1000000,date(1,120000,8))
            add(3,"A","half-even",True,200,1,0,None,date(2,123450,-5))
            add(4,"A","half-even",True,200,1,0,None,date(2,123450,-5))
            add(5,"Ä","fraction",True,200,3,1,None,date(3,1))
            add(6,"a","unknown",False,None,0,0,None,date(4))
            add(7,"a","x",False,429,3,4,500000,date(5))
            add(8,"A","z",True,200,3,4,250000,date(6))
            add(9,"A","Ω",True,200,3,4,750000,date(6))
            add(10,"a","free2",True,200,3,4,None,date(7))
            add(11,"A","older",True,200,2,1,1000000,date(-7200))
            add(12,"A","oldest",True,200,2,1,1000000,date(-172800))
            values=compare()
            assert values["requests"]==11 and values["priced_requests"]==10 and values["failures"]==2
            assert values["estimated_cost_usd"]==3.500003 and type(values["estimated_cost_usd"]) is float
            assert [g["status_code"] for g in values["by_status"]]==[None,429]
            groups=values["by_model"]
            assert groups[0]["model"]=="half-even" and groups[0]["requests"]==2
            assert [(g["provider"],g["model"]) for g in groups[1:]]==sorted((g["provider"],g["model"]) for g in groups[1:])
            by_model={(g["provider"],g["model"]):g["estimated_cost_usd"] for g in groups}
            assert by_model["A","half-even"]==0.000001 and by_model["Ä","fraction"]==0.000002
            assert by_model["a","unknown"] is None and by_model["A","whole"]==1.0 and by_model["z","free"]==0.0
            assert all(v is None or type(v) is float for v in by_model.values())
            recent={r["id"]:r for r in values["recent"]}
            for i,u in ((1,0.0),(2,1.0),(3,0.0),(4,0.0),(5,.000002),(7,.5),(10,0.0)):
                v=recent[str(UUID(int=i))]["estimated_cost_usd"]
                assert type(v) is float and v==u
            assert recent[str(UUID(int=1))]["task_id"]==task
            assert recent[str(UUID(int=2))]["created_at"].endswith(".120Z")
            assert recent[str(UUID(int=3))]["created_at"].endswith(".123450Z")
            assert recent[str(UUID(int=5))]["created_at"].endswith(".000001Z")
            assert recent[str(UUID(int=1))]["created_at"].endswith("Z") and "." not in recent[str(UUID(int=1))]["created_at"]
            assert [r["id"] for r in values["recent"] if r["id"] in (str(UUID(int=3)),str(UUID(int=4)))]==[str(UUID(int=4)),str(UUID(int=3))]
            assert compare("?hours=1")["requests"]==10
            assert compare("?hours=72")["requests"]==12
            for limit in (1,3,200):
                view=compare(f"?hours=24&recent_limit={limit}")
                assert view["recent"]==values["recent"][:limit] and view["by_model"]==groups
            print("PASS normal populated usage totals, typed f64/null all levels, reconstruction and original tie ordering, UTC dates, limits/windows",flush=True)
            # Unqualified selected dates are C-only holds. Do not invoke
            # Rust's potentially unrepresentable original date decoder.
            for stamp in ("infinity","10000-01-01T00:00:00Z"):
                add(99,"A","date-hold",True,200,1,1,0,stamp)
                before=snapshot()
                c=request(instances[1][2],PATH)
                assert c[0]==500 and c[2]==INTERNAL,c
                assert before==snapshot()
                fixture.sql(f"DELETE FROM ai_usage_events WHERE id='{UUID(int=99)}'")
            assert wire_equal(compare(),values)
            print("PASS two C-only selected date holds, original valid rows and snapshot preserved",flush=True)
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
