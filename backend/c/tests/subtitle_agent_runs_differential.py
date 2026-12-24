#!/usr/bin/env python3
"""Isolated PG18 actual Rust/C run list/detail and event hydration."""
import pathlib
import subprocess
import tempfile
from urllib.parse import urlencode
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

P="/subtitle/agents/runs"
R1="11111111-1111-4111-8111-000000000001"
R2="11111111-1111-4111-8111-000000000002"
R3="11111111-1111-4111-8111-000000000003"
R4="11111111-1111-4111-8111-000000000004"
R5="11111111-1111-4111-8111-000000000005"
TASK="22222222-2222-4222-8222-000000000001"
MISSING="33333333-3333-4333-8333-000000000001"

def seed():
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
      VALUES('{TASK}','youtube','https://example.invalid/video','authorized','created','rust');
      INSERT INTO subtitle_jobs(id,task_id,status)
      VALUES('44444444-4444-4444-8444-000000000001','{TASK}','running');
      INSERT INTO translation_agent_runs
      (id,status,term,task_id,parent_agent_run_id,steps,result,started_at,finished_at,created_at,updated_at)
      VALUES
      ('{R1}','running','root','{TASK}',NULL,'[]','{{"created_at":"opaque"}}',
       '2026-01-01T05:30:00+05:30',NULL,'2026-01-01T00:00:00.123Z','2026-01-01T00:00:00.000999Z'),
      ('{R2}','failed','child','{TASK}','{R1}','{{"bad":"steps"}}','[]',
       '2026-01-01T00:00:00.123456Z','2026-01-01T00:00:01Z','2026-01-01T00:00:00Z','2026-01-01T00:00:00.001Z'),
      ('{R3}','succeeded','grandchild','{TASK}','{R2}','[{{"action":"original"}}]','{{"ok":true}}',
       '2026-01-01T00:00:00Z',NULL,'2026-01-01T00:00:00Z','2026-01-01T00:00:00.001Z'),
      ('{R4}','running','unassigned',NULL,NULL,'null','null',
       '2026-01-02T00:00:00Z',NULL,'2026-01-02T00:00:00Z','2026-01-02T00:00:00Z'),
      ('{R5}','running','orphan',NULL,'{MISSING}','[]','{{}}',
       '2026-01-03T00:00:00Z',NULL,'2026-01-03T00:00:00Z','2026-01-03T00:00:00Z');
      UPDATE translation_agent_runs SET subtitle_job_id='44444444-4444-4444-8444-000000000001' WHERE id='{R1}';
      INSERT INTO translation_agent_events(id,run_id,event,created_at) VALUES
      ('10000000-0000-4000-8000-000000000002','{R1}','{{"action":"second"}}','2026-01-01T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000001','{R1}','{{"action":"first"}}','2026-01-01T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000003','{R1}','[]','2026-01-02T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000004','{R2}','{{"action":"child-event"}}','2026-01-02T00:00:00Z'),
      ('10000000-0000-4000-8000-000000000005','{R3}','{{"action":"ignored"}}','2026-01-02T00:00:00Z');""")

def snapshot():
    return fixture.sql("""SELECT jsonb_build_object('runs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id)
      FROM translation_agent_runs r),'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id)
      FROM translation_agent_events e))::text""")

def main():
    instances=[]
    try:
        db=fixture.initialize()
        seed()
        before=snapshot()
        with tempfile.TemporaryDirectory(prefix="vr-agent-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            queries=[{},{"status":" running "},{"status":"　"},{"status":"failed"},
                {"status":"Running"},{"limit":1},{"limit":0},{"limit":999},{"offset":1},
                {"offset":-1},{"offset":1000001},{"task_id":TASK},{"task_id":MISSING},
                {"unassigned":"true"},{"summary":"true"},{"summary":"true","task_id":TASK},
                {"summary":"true","unassigned":"true"},{"include_descendants":"true"},
                {"include_descendants":"true","status":"running","limit":2},
                {"include_descendants":"true","status":"running","limit":1},
                {"include_descendants":"true","status":"failed"},
                {"include_descendants":"true","offset":-1},{"unassigned":"true","task_id":TASK},
                {"include_descendants":"true","summary":"true"},
                {"include_descendants":"true","offset":1},
                {"include_descendants":"true","unassigned":"true"},
                {"include_descendants":"true","task_id":TASK},
                {"status":"x"*65},{"status":"run\u0085ning"},{"limit":"bad"},{"summary":"TRUE"},
                {"task_id":"invalid"}]
            paths=[P+("?"+urlencode(q) if q else "") for q in queries]
            paths.extend(P+"/"+rid for rid in (R1,R2,R3,R4,R5,MISSING,"invalid"))
            for path in paths:
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+path,headers)
                    b=read.call(instances[ci][2],prefix+path,headers)
                    assert a[0]==b[0],(path,a,b)
                    # Framework extractor bodies are not business DTOs.
                    if not any(s in path for s in ("limit=bad","summary=TRUE","task_id=invalid","/invalid")):
                        assert a==b,(path,a,b)
                    if path==P:
                        data={x["id"]:x for x in a[1]}
                        assert [e["action"] for e in data[R1]["steps"]]==["first","second"]
                        assert data[R2]["steps"]==[{"action":"child-event"}] and data[R2]["result"]=={}
                        assert data[R3]["steps"]==[{"action":"original"}]
                        assert data[R1]["subtitle_job_status"]=="running" and data[R2]["subtitle_job_status"] is None
                        assert data[R4]["steps"]==[] and data[R4]["result"]=={}
                        assert data[R1]["created_at"]=="2026-01-01T00:00:00.123Z"
                        assert data[R1]["updated_at"]=="2026-01-01T00:00:00.000999Z"
                        assert data[R2]["started_at"]=="2026-01-01T00:00:00.123456Z"
                        assert data[R1]["result"]=={"created_at":"opaque"} and data[R1]["finished_at"] is None
                        assert all("checkpoint" not in x and "normalized_term" not in x for x in a[1])
                print("PASS",path,flush=True)
            # Valid original UUID query forms (not route path aliases).
            forms=[TASK,TASK.replace("-",""),"{"+TASK+"}","urn:uuid:"+TASK,"UrN:UuId:"+TASK]
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                def compare_query(query,exact=True):
                    a=read.call(instances[ri][2],prefix+P+query,headers)
                    b=read.call(instances[ci][2],prefix+P+query,headers)
                    assert a[0]==b[0],(query,a,b)
                    if exact:assert a==b,(query,a,b)
                    return a,b
                canonical=compare_query("?"+urlencode({"task_id":TASK}))[0]
                assert canonical[0]==200 and {row["id"] for row in canonical[1]}=={R1,R2,R3}
                for task in forms:
                    a,_=compare_query("?"+urlencode({"task_id":task}))
                    assert a==canonical,(task,a,canonical)
                    a,_=compare_query("?"+urlencode({"task_id":task,"summary":"true","limit":2}))
                    assert a[0]==200 and len(a[1])==2 and all(r["steps"]==[] and r["result"]=={} for r in a[1])
                a,_=compare_query("?task_id="+MISSING.replace("-",""))
                assert a==(200,[])
                a,_=compare_query("?unknown=a&unknown=b")
                assert a[0]==200 and len(a[1])==5
                # A known duplicate is rejected before its second value,
                # even if that value is an invalid integer/UUID/bool.
                duplicates=[("status","running","failed"),("limit","1","bad"),
                    ("include_descendants","false","bogus"),("task_id",TASK,"bad"),
                    ("unassigned","false","bad"),("offset","0","bad"),("summary","true","bad")]
                for key,first,second in duplicates:
                    q="?"+urlencode([(key,first),(key,second)])
                    a,_=compare_query(q)
                    assert a==(400,"Failed to deserialize query string: duplicate field `"+key+"`"),(q,a)
                for q,want in (
                    ("?limit=1&limit=2&offset=bad","duplicate field `limit`"),
                    ("?status=&status=failed","duplicate field `status`"),
                    ("?limit=bad&limit=1","limit: invalid digit found in string"),
                    ("?status="+("x"*65)+"&limit=bad","limit: invalid digit found in string")):
                    a,_=compare_query(q)
                    assert a==(400,"Failed to deserialize query string: "+want),(q,a)
                # UUID framework diagnostic has crate-specific detail;
                # preserve plain status/class without claiming exact message.
                for q in ("?task_id=", "?task_id=invalid&task_id="+TASK):
                    a,b=compare_query(q,exact=False)
                    assert a[0]==400 and isinstance(a[1],str) and isinstance(b[1],str),(q,a,b)
                assert before==snapshot()
                print("PASS",prefix,"UUID query formats/filter DTO, all 7 duplicate fields, typed/order precedence and ignored unknowns",flush=True)
            for i in (0,2):
                assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            print("PASS",len(paths),"actual Rust/C dual-entry cases; exact DTO including timestamps and event hydration; auth/DB unchanged")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
