#!/usr/bin/env python3
"""Actual isolated Rust/C dictionary lookup including transactional usage accounting."""
import json
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
from subtitle_dictionary_write_differential import call,equivalent

# Prior helper installs its env_for at import. Explicitly disable writes;
# lookup must work and increment telemetry regardless of that gate.
import subtitle_dictionary_write_differential as write
write.gate="false"
P="/subtitle/dictionaries/lookup"
STAMP="2026-01-01T00:00:00Z"
S1,S2,S3,S4=[str(uuid4()) for _ in range(4)]
E=[str(uuid4()) for _ in range(11)]
def seed():
    fixture.sql(f"""DELETE FROM translation_dictionary_sources WHERE id IN ('{S1}','{S2}','{S3}','{S4}');
    INSERT INTO translation_dictionary_sources(id,name,slug,priority,enabled,domain,license,created_at,updated_at)
    VALUES ('{S1}','High','lookup-high',100,true,'electronics','MIT','{STAMP}','{STAMP}'),
           ('{S2}','Low','lookup-low',30,true,'general','CC0','{STAMP}','{STAMP}'),
           ('{S3}','Off','lookup-off',200,false,'electronics','MIT','{STAMP}','{STAMP}'),
           ('{S4}','Wildcard','lookup-wild',20,true,'','MIT','{STAMP}','{STAMP}');""")
    entries=[
      (E[0],S1,"en","zh","PCB trace","pcb trace","走线","circuit","hardware",.85,True,3),
      (E[1],S2,"en","zh","PCB Trace","pcb trace","PCB走线","low","electronics",.92,True,5),
      (E[2],S1,"en","zh","PCB trace extended","pcb trace extended","扩展走线","fuzzy","electronics",.95,True,0),
      (E[3],S3,"en","zh","PCB trace","pcb trace","off source","off","electronics",1.0,True,9),
      (E[4],S1,"en","zh","PCB trace disabled","pcb trace","off entry","off","electronics",1.0,False,4),
      (E[5],S4,"","zh","PCB trace","pcb trace","wild","wild","",.6,True,4),
      (E[6],S2,"en","de","PCB trace","pcb trace","Leiterplatte","other","general",.7,True,1),
      (E[7],S1,"en","zh","İSTANBUL","i\u0307stanbul","城","case","hardware",1.0,True,1),
      (E[8],S1,"en","zh","ΟΣ","ος","希腊","case","hardware",.99,True,2),
      (E[9],S4,"","zh","---","","分隔符","empty norm","",.3,True,6),
      (E[10],S1,"en","zh","resistor","resistor","电阻","resistor","hardware",1.0,True,0)
    ]
    for id,source,sl,tl,term,norm,translation,definition,domain,quality,enabled,usage in entries:
        vals=[id,source,sl,tl,term,norm,json.dumps(["",None,"　",translation],ensure_ascii=False),translation,
              definition,domain]
        fixture.sql("INSERT INTO translation_dictionary_entries(id,source_id,source_lang,target_lang,term,normalized_term,"
            "translations,translation_text,definition,domain,quality,enabled,usage_count,created_at,updated_at) VALUES("
            +",".join(fixture.literal(v) for v in vals)+f",{quality},{str(enabled).lower()},{usage},'{STAMP}','{STAMP}')")
def snapshot():
    return json.loads(fixture.sql(f"""SELECT jsonb_object_agg(id,jsonb_build_object('usage',usage_count,
       'looked',last_lookup_at IS NOT NULL,'changed',updated_at<> '{STAMP}'::timestamptz,
       'same_timestamp',last_lookup_at IS NULL OR last_lookup_at=updated_at))::text
       FROM translation_dictionary_entries WHERE source_id IN ('{S1}','{S2}','{S3}','{S4}')"""))
def invoke(port,prefix,headers,body):
    return call(port,prefix+P,"POST",body,headers)
def exercise(port,prefix,headers):
    seed()
    results=[]
    cases=[
      ({"term":"  PCB___Trace　","source_lang":" en ","target_lang":" zh ","limit":0,"min_quality":-1.0},200),
      ({"term":"PCB:Trace"},200),
      ({"term":"PCB/Trace","domain":"electronics"},200),
      ({"term":"PCB|Trace","source_lang":"ja"},200),
      ({"term":"PCB-Trace","target_lang":"　"},200),
      ({"term":"PCB　Trace","limit":500},200),
      ({"term":"trace","exact":False,"min_quality":-0.5,"limit":500},200),
      ({"term":"电路","exact":False},200),
      ({"term":"PCB%","exact":False},200),
      ({"term":"PCB trace","target_lang":"de"},200),
      ({"term":"PCB trace","min_quality":2.0},200),
      ({"term":"resistor","min_quality":2.0},200),
      ({"term":"İSTANBUL"},200),
      ({"term":"ΟΣ"},200),
      ({"term":"---"},200),
      ({"term":"　 \n\t"},200),
      ({"term":"not-found"},200),
      ({},422),
      ({"term":None},422),
      ({"term":"PCB","limit":"1"},422),
      ({"term":"PCB","min_quality":None},422),
      ({"term":"PCB","exact":"false"},422),
      ({"term":"PCB","domain":None},422),
      (b'{"term":"PCB","term":"trace"}',422),
      (b'{"term":',400),
    ]
    for i,(body,expected) in enumerate(cases):
        pre=snapshot()
        status,data=invoke(port,prefix,headers,body)
        post=snapshot()
        assert status==expected,(i,body,status,data)
        if status==200:
            assert data["count"]==len(data["results"])
            seen={x["id"] for x in data["results"]}
            for x in data["results"]:
                assert x["usage_count"]==pre[x["id"]]["usage"],(i,"projection must precede increment")
            for id,before in pre.items():
                after=post[id]
                assert after["usage"]==before["usage"]+(id in seen),(i,id,before,after)
                if id in seen: assert after["looked"] and after["changed"] and after["same_timestamp"]
                else: assert after==before,(i,id,before,after)
            results.append((status,equivalent(data),post))
        else:
            assert pre==post
            results.append((status,None,post))
        if i==0: assert data["count"]==1 and data["results"][0]["id"]==E[0]
        if i==12: assert data["count"]==1 and data["results"][0]["id"]==E[7]
        if i==13: assert data["count"]==1 and data["results"][0]["id"]==E[8]
        if i==15: assert data=={"count":0,"results":[]}
    # Repeat exact lookup concurrently. Pre-increment DTO ordering can race
    # in Rust's read-committed transaction; final count must never lose updates.
    pre=snapshot()
    with ThreadPoolExecutor(max_workers=4) as pool:
        replies=list(pool.map(lambda _:invoke(port,prefix,headers,{"term":"resistor"}),range(4)))
    assert all(status==200 and data["count"]==1 and data["results"][0]["id"]==E[10] for status,data in replies)
    assert snapshot()[E[10]]["usage"]==pre[E[10]]["usage"]+4
    # Force overflow on second selected row. Earlier increments must roll
    # back as part of the same transaction; no partial lookup accounting.
    fixture.sql(f"UPDATE translation_dictionary_entries SET usage_count=2147483647 WHERE id='{E[1]}'")
    pre=snapshot()
    status,data=invoke(port,prefix,headers,{"term":"PCB trace","limit":2})
    assert status==500,(status,data)
    assert snapshot()==pre,"partial transaction writes after second-row overflow"
    results.append(("rollback",status,post))
    return results

def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="v2-dict-lookup-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                a=exercise(instances[ri][2],prefix,headers)
                b=exercise(instances[ci][2],prefix,headers)
                # Natural timestamps are normalized; SQL effects compare on
                # every request, including all usage counts and flags.
                assert len(a)==len(b)
                for i,(x,y) in enumerate(zip(a,b)):
                    assert x==y,(i,x,y)
                before=snapshot()
                for idx in (ri,ci):
                    assert invoke(instances[idx][2],prefix,{},{"term":"PCB trace"})[0]==401
                    if not prefix:
                        assert invoke(instances[idx][2],prefix,{"x-videoroll-internal-token":"wrong"},{"term":"PCB trace"})[0]==403
                assert snapshot()==before
                print("PASS",prefix or "standalone",len(a)-1,"lookup cases; repeated/concurrent counts, full rollback and auth, gate=false",flush=True)
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
