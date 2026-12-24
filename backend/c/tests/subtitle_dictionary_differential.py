#!/usr/bin/env python3
"""Isolated real Rust/C dictionary read differential, including service HMAC."""
import datetime
import hashlib
import hmac
import json
import os
import pathlib
import secrets
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import Request, urlopen
from uuid import uuid4

import source_recovery_differential as fixture

SECRET = secrets.token_hex(24)
HEADER = {"x-videoroll-internal-token": "v1." +
          hmac.new(SECRET.encode(), b"videoroll-internal-service:v1",
                   hashlib.sha256).hexdigest()}
API = {"x-videoroll-v2-internal-token": fixture.TOKEN}

def call(port, endpoint, headers, method='GET'):
    try:
        response = urlopen(Request(f"http://127.0.0.1:{port}{endpoint}",
                                   headers=headers, method=method,
                                   data=b'{}' if method in ('POST','PUT','DELETE') else None), timeout=10)
    except HTTPError as error:
        response = error
    with response:
        body = response.read()
        try:
            body = json.loads(body)
        except ValueError:
            body = body.decode("utf-8", "replace")
        return response.status, body

def service(binary, root, db, role='subtitle-service'):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = dict(fixture.env_for(root, db), VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",
               INTERNAL_API_SECRET=SECRET)
    log = (root / (binary.name+".service.log")).open("wb")
    proc = subprocess.Popen([str(binary),"service",role],
                            env=env, stdout=log, stderr=log)
    for _ in range(120):
        if proc.poll() is not None:
            log.close()
            raise RuntimeError((root/(binary.name+".service.log")).read_text()[-2000:])
        try:
            if call(port,"/health",{})[0]==200:
                return proc,log,port
        except OSError:
            pass
        time.sleep(.1)
    fixture.stop((proc,log,port))
    raise RuntimeError("service startup timeout")

def canonical(value):
    # Different serializers spell the same timestamptz instant Z/+00:00.
    if isinstance(value,list):
        return [canonical(x) for x in value]
    if isinstance(value,dict):
        result = {k:canonical(v) for k,v in value.items()}
        for key in ("created_at","updated_at"):
            if key in result:
                result[key]=datetime.datetime.fromisoformat(result[key])
        return result
    return value

def wire_equal(a,b):
    """Exact DTO values/types, including sign of zero; not JSON key order."""
    import math
    if type(a) is not type(b):return False
    if isinstance(a,list):return len(a)==len(b) and all(wire_equal(x,y) for x,y in zip(a,b))
    if isinstance(a,dict):return a.keys()==b.keys() and all(wire_equal(a[k],b[k]) for k in a)
    if isinstance(a,float) and a==b==0:return math.copysign(1,a)==math.copysign(1,b)
    return a==b


def dictionary_snapshot():
    return fixture.sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM translation_dictionary_sources s),"
        "(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_dictionary_entries e))::text)")


def typed_wire_cases(instances):
    import math
    source=str(uuid4())
    opaque={"created_at":"fixture-not-a-date","nested":[{"updated_at":"keep +00:00","quality":0}]}
    fixture.sql(f"""INSERT INTO translation_dictionary_sources
        (id,name,slug,domain,priority,metadata,created_at,updated_at)
        VALUES ('{source}','wire DTO fixture','wire-dto','wire',85,
        {fixture.literal(json.dumps(opaque))}::jsonb,'2026-01-01T00:00:00.120000+08:00',
        '2026-01-02T00:00:00.123450-05:00')""")
    rows=[
        ("zero","0",0.0,"2026-02-01T00:00:00Z"),
        ("one","1",1.0,"2026-02-02T00:00:00.120000Z"),
        ("negative-zero","'-0'::float8",-0.0,"2026-02-03T00:00:00.123450+08:00"),
        ("decimal","0.125",0.125,"2026-02-04T00:00:00.000001Z"),
        ("micro","0.000001",0.000001,"2026-02-05T00:00:00.001000-05:00"),
        ("integer-float","42",42.0,"2026-02-06T00:00:00.000010Z"),
        ("nan","'NaN'::float8",None,"2026-02-07T00:00:00Z"),
        ("infinity","'Infinity'::float8",None,"2026-02-08T00:00:00Z"),
        ("negative-infinity","'-Infinity'::float8",None,"2026-02-09T00:00:00Z")]
    values=[]
    for name,quality,_,date in rows:
        term="wire-quality-"+name
        values.append(f"('{uuid4()}','{source}','en','zh','{term}','{term}',"
            f"'[\" fixture \",null,7,\"　\"]'::jsonb,{fixture.literal(json.dumps(opaque))}::jsonb,"
            f"{quality},'2026-01-01T00:00:00.123456+08:00','{date}')")
    fixture.sql("INSERT INTO translation_dictionary_entries"
        "(id,source_id,source_lang,target_lang,term,normalized_term,translations,metadata,quality,created_at,updated_at)"
        " VALUES "+",".join(values))
    before=dictionary_snapshot()
    source_path="/subtitle/dictionaries/sources?q=wire-dto"
    entry_path=f"/subtitle/dictionaries/entries?source_id={source}"
    for ri,ci,prefix,headers in ((0,2,"/api/v1",API),(1,3,"",HEADER)):
        def pair(path):
            a,b=[call(instances[i][2],prefix+path,headers) for i in (ri,ci)]
            assert a[0]==b[0]==200 and wire_equal(a[1],b[1]),(path,a,b)
            assert dictionary_snapshot()==before
            return a[1]
        s=pair(source_path)
        assert len(s)==1 and s[0]["created_at"]=="2025-12-31T16:00:00.120Z"
        assert s[0]["updated_at"]=="2026-01-02T05:00:00.123450Z" and s[0]["metadata"]==opaque
        entries=pair(entry_path)
        assert len(entries)==len(rows)
        assert [e["term"] for e in entries]==["wire-quality-"+name for name,_,_,_ in reversed(rows)]
        for e,(name,_,expected,_) in zip(entries,reversed(rows)):
            assert wire_equal(e["quality"],expected),(name,e["quality"],expected)
            assert e["metadata"]==opaque and e["translations"]==[" fixture "]
            assert e["created_at"]=="2025-12-31T16:00:00.123456Z"
        neg=next(e for e in entries if e["term"]=="wire-quality-negative-zero")
        assert math.copysign(1,neg["quality"])==-1,neg
        precision={e["term"]:e["updated_at"] for e in entries}
        assert precision["wire-quality-zero"]=="2026-02-01T00:00:00Z"
        assert precision["wire-quality-one"]=="2026-02-02T00:00:00.120Z"
        assert precision["wire-quality-negative-zero"]=="2026-02-02T16:00:00.123450Z"
        assert precision["wire-quality-decimal"]=="2026-02-04T00:00:00.000001Z"
        assert precision["wire-quality-micro"]=="2026-02-05T05:00:00.001Z"
        assert precision["wire-quality-integer-float"]=="2026-02-06T00:00:00.000010Z"
        assert pair(entry_path+"&limit=2&offset=1")==entries[1:3]
    print("PASS exact ordinary dictionary UTC AutoSi, float/nonfinite/null wire types, negative zero, opaque metadata and pagination",flush=True)

    # Only C is called on these unqualified selected rows; no Chrono panic
    # or claim of original equivalence for uncommon/invalid values.
    bad_source=str(uuid4());bad_extended=str(uuid4())
    fixture.sql(f"""INSERT INTO translation_dictionary_sources(id,name,slug,created_at)
        VALUES ('{bad_source}','wire held infinity','wire-held-inf','infinity'),
        ('{bad_extended}','wire held year','wire-held-year','10000-01-01 00:00:00+00')""")
    bad_rows=[
        ("date","0","10000-01-01 00:00:00+00"),("infinite-date","0","infinity"),
        ("quality-high","'1.2e308'::float8","2026-01-01Z"),
        ("quality-tiny","'1e-309'::float8","2026-01-01Z")]
    for name,quality,date in bad_rows:
        term="wire-held-"+name
        fixture.sql(f"INSERT INTO translation_dictionary_entries(id,source_id,term,normalized_term,quality,created_at)"
                    f" VALUES('{uuid4()}','{source}','{term}','{term}',{quality},'{date}')")
    before=dictionary_snapshot()
    for ci,prefix,headers in ((2,"/api/v1",API),(3,"",HEADER)):
        for q in ("wire-held-inf","wire-held-year"):
            assert call(instances[ci][2],prefix+"/subtitle/dictionaries/sources?q="+q,headers)[0]==500
        for name,_,_ in bad_rows:
            assert call(instances[ci][2],prefix+entry_path+"&q=wire-held-"+name,headers)[0]==500
        # Qualification is after selection/filters: bad other rows cannot
        # block an otherwise valid filtered read.
        assert call(instances[ci][2],prefix+source_path,headers)[0]==200
        status,items=call(instances[ci][2],prefix+entry_path+"&q=wire-quality",headers)
        assert status==200 and len(items)==len(rows)
        assert dictionary_snapshot()==before
    print("PASS six conservative selected-row holds each entry and valid filtered rows unaffected",flush=True)


def main():
    db = fixture.initialize()
    instances=[]
    try:
        with tempfile.TemporaryDirectory(prefix="v2-dictionary-diff-") as tmp:
            root=pathlib.Path(tmp)
            s1,s2,e1,e2,e3=[str(uuid4()) for _ in range(5)]
            fixture.sql(f"""INSERT INTO translation_dictionary_sources
              (id,name,slug,description,domain,priority,enabled,metadata,created_at,updated_at)
              VALUES ('{s1}','Circuit Dictionary','circuit','electrical engineering','electronics',80,true,
              '{{"nested":[1,2]}}','2026-01-01T00:00:00Z','2026-01-02T00:00:00Z'),
              ('{s2}','General','general','broad vocabulary','general',25,false,'{{}}',
              '2026-01-01T00:00:00Z','2026-01-03T00:00:00Z');
              INSERT INTO translation_dictionary_entries
              (id,source_id,source_lang,target_lang,term,normalized_term,translations,
               translation_text,definition,domain,quality,enabled,usage_count,created_at,updated_at)
              VALUES ('{e1}','{s1}','en','zh','PCB','pcb','["",null,7,"　"," 电路板 ","走线"]',
              '电路板','printed circuit board','hardware',0.95,true,3,'2026-01-01Z','2026-01-03Z'),
              ('{e2}','{s1}','en','zh','PCB trace','pcb trace','["走线"]','走线','circuit',
               'electronics',0.82,false,2,'2026-01-01Z','2026-01-02Z'),
              ('{e3}','{s2}','de','zh','Leiterplatte','leiterplatte','{{"bad":1}}','电路板',
               'foreign','general',0.1,true,0,'2026-01-01Z','2026-01-04Z');""")
            before=dictionary_snapshot()
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(service(binary,root,db))
            paths=[]
            for route,queries in (
                ("import-presets",[{}]),
                ("sources",[{},{"q":" Circuit "},{"q":"　Circuit　"},{"enabled":"false"},
                            {"q":"electrical engineering"},{"limit":"0"},{"limit":"501"},{"q":"missing"}]),
                ("entries",[{},{"source_id":s1},{"source_id":s2},{"q":"PCB"},{"q":" 电路板 "},
                            {"enabled":"false"},{"source_lang":"de"},{"target_lang":"missing"},
                            {"domain":"electronics"},{"domain":"hardware"},{"limit":"1","offset":"1"},
                            {"limit":"0","offset":"-9"},{"offset":"100"},{"q":"missing"}])
            ):
                for q in queries:
                    paths.append("/subtitle/dictionaries/"+route+("?"+urlencode(q) if q else ""))
            for i,p in enumerate(paths):
                for ri,ci,prefix,headers in ((0,2,"/api/v1",API),(1,3,"",HEADER)):
                    ra=call(instances[ri][2],prefix+p,headers)
                    ca=call(instances[ci][2],prefix+p,headers)
                    assert ra[0]==ca[0]==200,(p,ra,ca)
                    assert wire_equal(ra[1],ca[1]),(p,ra,ca)
                print("PASS",i,p,flush=True)
            for p in ("sources?enabled=yes","sources?limit=bad","entries?source_id=bad",
                      "entries?offset=bad"):
                path="/subtitle/dictionaries/"+p
                for ri,ci,prefix,headers in ((0,2,"/api/v1",API),(1,3,"",HEADER)):
                    assert call(instances[ri][2],prefix+path,headers)[0]==call(instances[ci][2],prefix+path,headers)[0]==400,p
            for p in paths[:2]:
                for headers,code in (({},401),({"x-videoroll-internal-token":"wrong"},403)):
                    assert call(instances[1][2],p,headers)==call(instances[3][2],p,headers)
                    assert call(instances[3][2],p,headers)[0]==code
                assert call(instances[0][2],"/api/v1"+p,{})[0]==call(instances[2][2],"/api/v1"+p,{})[0]==401
            after=dictionary_snapshot()
            assert before==after,"list reads mutated entry usage or state"
            print("PASS",len(paths),"positive cases on both API and standalone; malformed query, HMAC and read-only state")
            typed_wire_cases(instances)
    finally:
        for i in reversed(instances):
            fixture.stop(i)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,
                           stdout=subprocess.DEVNULL)

if __name__=="__main__":
    main()
