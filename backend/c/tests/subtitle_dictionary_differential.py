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
            before=fixture.sql("SELECT jsonb_agg(to_jsonb(e) ORDER BY id)::text FROM translation_dictionary_entries e")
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
                    assert canonical(ra[1])==canonical(ca[1]),(p,ra,ca)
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
            after=fixture.sql("SELECT jsonb_agg(to_jsonb(e) ORDER BY id)::text FROM translation_dictionary_entries e")
            assert before==after,"list reads mutated entry usage or state"
            print("PASS",len(paths),"positive cases on both API and standalone; malformed query, HMAC and read-only state")
    finally:
        for i in reversed(instances):
            fixture.stop(i)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,
                           stdout=subprocess.DEVNULL)

if __name__=="__main__":
    main()
