#!/usr/bin/env python3
"""Real Rust/C source + entry update/delete differential on isolated PG18."""
import json
import pathlib
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

S,E,E2,MISSING=[str(uuid4()) for _ in range(4)]
STAMP="2026-01-01T00:00:00Z"
P="/subtitle/dictionaries/"
original_env=fixture.env_for
def env_for(root,db):
    return dict(original_env(root,db),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
fixture.env_for=env_for

def reset():
    fixture.sql(f"""DELETE FROM translation_dictionary_sources WHERE id='{S}';
      INSERT INTO translation_dictionary_sources
      (id,name,slug,priority,enabled,metadata,entry_count,created_at,updated_at)
      VALUES ('{S}','Circuit','circuit-write-test',80,true,'{{"revision":1}}',2,'{STAMP}','{STAMP}');
      INSERT INTO translation_dictionary_entries
      (id,source_id,source_lang,target_lang,term,normalized_term,translations,
       translation_text,enabled,usage_count,created_at,updated_at)
       VALUES ('{E}','{S}','en','zh','PCB','pcb','["",null,"　"," 电路板 ","走线"]',
       '电路板',true,3,'{STAMP}','{STAMP}'),('{E2}','{S}','en','zh','wire','wire','["线"]',
       '线',true,2,'{STAMP}','{STAMP}');
      INSERT INTO translation_dictionary_import_batches(id,source_id,status)
       VALUES(gen_random_uuid(),'{S}','completed');""")
def snapshot():
    return json.loads(fixture.sql(f"""SELECT jsonb_build_object(
      'sources',COALESCE((SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM translation_dictionary_sources s WHERE id='{S}'),'[]'),
      'entries',COALESCE((SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_dictionary_entries e WHERE source_id='{S}'),'[]'),
      'batches',(SELECT count(*) FROM translation_dictionary_import_batches WHERE source_id='{S}'))::text"""))

def call(port,path,method,body,headers,media="application/json"):
    h=dict(headers)
    if media is not None: h["Content-Type"]=media
    data=body if isinstance(body,bytes) else json.dumps(body).encode() if body is not None else None
    try:
        response=urlopen(Request(f"http://127.0.0.1:{port}{path}",data=data,method=method,headers=h),timeout=10)
    except HTTPError as err: response=err
    with response:
        data=response.read()
        try: value=json.loads(data)
        except ValueError: value=data.decode(errors="replace")
        return response.status,value

def equivalent(value):
    if isinstance(value,list):return [equivalent(x) for x in value]
    if isinstance(value,dict):
        v={k:equivalent(x) for k,x in value.items()}
        if "updated_at" in v:
            v["updated_at"]="initial" if read.canonical({"updated_at":v["updated_at"]})==read.canonical({"updated_at":STAMP}) else "changed"
        if "created_at" in v:v["created_at"]=read.canonical({"created_at":v["created_at"]})["created_at"]
        return v
    return value

def exercise(port,prefix,headers):
    reset()
    source=P+"sources/"+S
    entry=P+"entries/"+E
    outcomes=[]
    ops=[
        ("PUT",source,{},200),
        ("PUT",source,{"enabled":None,"priority":None,"domain":None,"description":None},200),
        ("PUT",source,{"unknown":1},200),
        ("PUT",source,{"priority":1001},400),
        ("PUT",source,{"priority":-1001},400),
        ("PUT",source,{"priority":2147483648},422),
        ("PUT",source,{"priority":1.5},422),
        ("PUT",source,{"enabled":"true"},422),
        ("PUT",source,{"domain":12},422),
        ("PUT",source,b'{"priority":1,"priority":2}',422),
        ("PUT",entry,{},422),
        ("PUT",entry,{"enabled":None},422),
        ("PUT",entry,{"enabled":0},422),
        ("PUT",entry,{"enabled":True,"ignored":1},200),
        ("PUT",source,{"enabled":False,"priority":-1000,"domain":"　半导体　","description":"  note \n"},200),
        ("PUT",source,{"domain":"　"},200),
        ("PUT",entry,{"enabled":False},200),
        ("PUT",entry,{"enabled":False},200),
        ("PUT",P+"sources/"+MISSING,{},404),
        ("PUT",P+"entries/"+MISSING,{"enabled":True},404),
        ("DELETE",entry,None,200),
        ("DELETE",entry,None,404),
        ("DELETE",source,None,200),
        ("DELETE",source,None,404),
        ("PUT",source,{"enabled":True},404),
    ]
    for i,(method,path,body,expected) in enumerate(ops):
        pre=snapshot()
        status,data=call(port,prefix+path,method,body,headers)
        post=snapshot()
        assert status==expected,(i,method,path,body,status,data)
        if status!=200 or i in (0,1,2):
            assert pre==post,(i,"invalid or no-op changed state",pre,post)
        if i==14:
            assert data["domain"]=="半导体" and data["description"]=="note"
        if i==22:
            assert not post["entries"] and post["batches"]==0 and not post["sources"]
        # Framework-level typed JSON extractor errors differ in exact body;
        # preserve exact business errors and successful DTO otherwise.
        value=equivalent(data) if status!=422 else None
        outcomes.append((status,value,equivalent(post)))
    return outcomes

def main():
    global gate
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="v2-dict-write-") as tmp:
            root=pathlib.Path(tmp)
            for gate in ("true","false"):
                instances=[]
                try:
                    for binary in (fixture.RUST,fixture.C):
                        instances.append(fixture.start(binary,root,db))
                        instances.append(read.service(binary,root,db))
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        if gate=="true":
                            a=exercise(instances[ri][2],prefix,headers)
                            b=exercise(instances[ci][2],prefix,headers)
                            assert len(a)==len(b)
                            for i,(x,y) in enumerate(zip(a,b)):
                                assert x==y,(i,x,y)
                            print("PASS",prefix or "standalone",len(a),"write/status/state scenarios",flush=True)
                        reset()
                        pre=snapshot()
                        for method,path,body in (
                            ("PUT",P+"sources/"+S,{"priority":55}),
                            ("PUT",P+"entries/"+E,{"enabled":False}),
                            ("DELETE",P+"sources/"+S,None),
                            ("DELETE",P+"entries/"+E,None)):
                            if gate=="false":
                                a=call(instances[ri][2],prefix+path,method,body,headers)
                                b=call(instances[ci][2],prefix+path,method,body,headers)
                                assert a==b==(409,{"detail":"conflict: V1 dictionary writes disabled"}),(a,b)
                            for i in (ri,ci):
                                assert call(instances[i][2],prefix+path,method,body,{})[0]==401
                                if not prefix:
                                    assert call(instances[i][2],path,method,body,{"x-videoroll-internal-token":"wrong"})[0]==403
                        assert snapshot()==pre
                    if gate=="false": print("PASS write gate + anonymous + HMAC rejection, unchanged DB",flush=True)
                finally:
                    for i in reversed(instances):fixture.stop(i)
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__": main()
