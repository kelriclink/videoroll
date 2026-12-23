#!/usr/bin/env python3
"""Isolated actual Rust/C knowledge management list/delete and original FK effects."""
import json
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlencode
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
from subtitle_dictionary_write_differential import call
import subtitle_dictionary_write_differential as write

K1,K2,K3,RUN,MATCH,TASK=[str(uuid4()) for _ in range(6)]
P="/subtitle/knowledge/items"
STAMP="2026-01-01T00:00:00Z"
def seed():
    # This is the exact legacy auto_migrate.py table, absent from the compact
    # Rust integration bootstrap; original Python deployments retain it.
    fixture.sql(f"""CREATE TABLE IF NOT EXISTS translation_term_matches (
          id UUID PRIMARY KEY, task_id UUID, subtitle_job_id UUID,
          knowledge_item_id UUID REFERENCES translation_knowledge_items(id) ON DELETE SET NULL,
          term TEXT NOT NULL DEFAULT '', normalized_term TEXT NOT NULL DEFAULT '',
          segment_start DOUBLE PRECISION, segment_end DOUBLE PRECISION,
          raw_context TEXT NOT NULL DEFAULT '', decision TEXT NOT NULL DEFAULT '',
          created_at TIMESTAMPTZ NOT NULL DEFAULT now());
        DELETE FROM translation_agent_runs WHERE id='{RUN}';
        DELETE FROM translation_term_matches WHERE id='{MATCH}';
        DELETE FROM translation_knowledge_items WHERE id IN ('{K1}','{K2}','{K3}');
        INSERT INTO translation_knowledge_items
          (id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,
           description,sources,confidence,status,created_by,usage_count,embedding,embedding_model,
           embedding_text_hash,last_verified_at,created_at,updated_at)
          VALUES
          ('{K1}','term','PCB trace','pcb trace','走线','zh','electronics',
           '["Trace","走线"]','','','Printed circuit board','[{{"source":"fixture","license":"MIT","created_at":"opaque-not-a-timestamp"}}]',
           .9,'approved','dictionary_import',4,'[1,2,3]','fixture-model','secret-hash',
           '2026-01-01T05:30:00.123+05:30','{STAMP}','2026-01-03T00:00:00.000999Z'),
          ('{K2}','document','','','', 'zh','mechanical',
           '{{"legacy":"bad"}}','Bearing','Ball bearing and PCB housing','Mechanics',
           '"legacy-source"',.8,'pending','manual',1,NULL,'','','2026-01-02T05:30:00.123456+05:30',
           '2026-01-02T00:00:00.123Z','2026-01-03T00:00:00.001Z'),
          ('{K3}','term','resistor','resistor','电阻','zh','electronics',
           'null','', '', 'An electrical component','[]',.99,'rejected','manual',0,
           NULL,'','',NULL,'{STAMP}','2026-01-02T00:00:00Z');
        INSERT INTO translation_agent_runs(id,knowledge_item_id,term,status,task_id)
          VALUES('{RUN}','{K1}','PCB trace','completed','{TASK}');
        INSERT INTO translation_term_matches(id,knowledge_item_id,term,decision,task_id)
          VALUES('{MATCH}','{K1}','PCB trace','accepted','{TASK}');""")
def snapshot():
    return json.loads(fixture.sql(f"""SELECT jsonb_build_object(
       'items',COALESCE((SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM translation_knowledge_items i
          WHERE id IN ('{K1}','{K2}','{K3}')),'[]'),
       'agent',(SELECT jsonb_build_object('knowledge_item_id',knowledge_item_id,'term',term,'status',status,'task',task_id)
          FROM translation_agent_runs WHERE id='{RUN}'),
       'match',(SELECT jsonb_build_object('knowledge_item_id',knowledge_item_id,'term',term,'decision',decision,'task',task_id)
          FROM translation_term_matches WHERE id='{MATCH}'))::text"""))
def request(port,a,b,verb,headers):
    return call(port,a+b,verb,None,headers)
def exercise(port,prefix,headers,enabled):
    seed()
    before=snapshot()
    outcomes=[]
    filters=[{},{"item_type":"term"},{"item_type":" term "},{"status":"approved"},
             {"status":" pending "},{"q":"PCB"},{"q":"  PCB  "},{"q":"　走线　"},
             {"q":"Bearing"},{"q":"electrical component"},{"q":"electronics"},
             {"domain":" electronics　"},{"domain":"%nic%"},{"item_type":"term","domain":"electronics","status":"rejected"},
             {"q":"notfound"},{"item":K1},{"item_type":"","status":"","q":"","domain":""},
             {"q":"　"},{"limit":1,"offset":1},{"limit":0,"offset":-1},
             {"limit":999},{"offset":999}]
    for q in filters:
        path=P+("?"+urlencode(q) if q else "")
        status,data=request(port,prefix,path,"GET",headers)
        assert status==200,(q,status,data)
        assert all("embedding" not in item and "embedding_text_hash" not in item and "normalized_term" not in item for item in data)
        assert all(isinstance(item["aliases"],list) and isinstance(item["sources"],list) for item in data)
        if not q:
            assert [x["id"] for x in data]==[K2,K1,K3]
            by_id={x["id"]:x for x in data}
            assert by_id[K1]["created_at"]=="2026-01-01T00:00:00Z"
            assert by_id[K1]["updated_at"]=="2026-01-03T00:00:00.000999Z"
            assert by_id[K1]["last_verified_at"]=="2026-01-01T00:00:00.123Z"
            assert by_id[K2]["created_at"]=="2026-01-02T00:00:00.123Z"
            assert by_id[K2]["updated_at"]=="2026-01-03T00:00:00.001Z"
            assert by_id[K2]["last_verified_at"]=="2026-01-02T00:00:00.123456Z"
            assert by_id[K3]["updated_at"]=="2026-01-02T00:00:00Z"
            assert by_id[K3]["last_verified_at"] is None
            assert by_id[K1]["sources"][0]["created_at"]=="opaque-not-a-timestamp"
        if q=={"item_type":" term "}: assert data==[]
        outcomes.append((status,data))
    for q in ("limit=nope","offset=nope"):
        status,data=request(port,prefix,P+"?"+q,"GET",headers)
        assert status==400,(status,data)
        outcomes.append((status,None))
    assert before==snapshot(),"listing changed source state"
    path=P+"/"+K1
    for bad in ({}, {"x-videoroll-internal-token":"wrong"} if not prefix else {}):
        status,_=request(port,prefix,path,"DELETE",bad)
        assert status== (403 if bad else 401)
    assert snapshot()==before
    if enabled:
        with ThreadPoolExecutor(max_workers=2) as pool:
            replies=list(pool.map(lambda _: request(port,prefix,path,"DELETE",headers),range(2)))
        assert sorted(x[0] for x in replies)==[200,404],replies
        assert (200,{"deleted":True}) in replies
        assert (404,{"detail":"resource not found: knowledge item not found"}) in replies
        post=snapshot()
        expected=dict(before)
        expected["items"]=[x for x in before["items"] if x["id"]!=K1]
        expected["agent"]=dict(before["agent"],knowledge_item_id=None)
        expected["match"]=dict(before["match"],knowledge_item_id=None)
        assert post==expected,(post,expected)
        assert request(port,prefix,path,"DELETE",headers)==(404,{"detail":"resource not found: knowledge item not found"})
        assert request(port,prefix,P+"/"+K2,"DELETE",headers)==(200,{"deleted":True})
        assert request(port,prefix,P+"/"+K3,"DELETE",headers)==(200,{"deleted":True})
        assert request(port,prefix,P,"GET",headers)==(200,[])
        outcomes.append(("delete-FK",post))
    else:
        expected=(409,{"detail":"conflict: V1 knowledge deletion disabled"})
        assert request(port,prefix,path,"DELETE",headers)==expected
        assert request(port,prefix,P+"/"+str(uuid4()),"DELETE",headers)==expected
        assert snapshot()==before
        outcomes.append(("gate",expected))
    return outcomes

def main():
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="v2-knowledge-read-delete-") as tmp:
            root=pathlib.Path(tmp)
            for enabled in (True,False):
                write.gate="true" if enabled else "false"
                instances=[]
                try:
                    for binary in (fixture.RUST,fixture.C):
                        instances.append(fixture.start(binary,root,db))
                        instances.append(read.service(binary,root,db))
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        a=exercise(instances[ri][2],prefix,headers,enabled)
                        b=exercise(instances[ci][2],prefix,headers,enabled)
                        assert a==b,(prefix,enabled,a,b)
                        print("PASS",prefix or "standalone","gate",enabled,len(a)-1,
                              "list cases; auth, duplicate/parallel delete, preserved FK history",flush=True)
                finally:
                    for i in reversed(instances):fixture.stop(i)
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
