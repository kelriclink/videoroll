#!/usr/bin/env python3
"""Actual dual-entry malformed-only Rust/C proxy diagnostic extractor.
Never call original Rust with valid typed input (it would perform network).
"""
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen

import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_model_proxy_typed_differential import EXACT,TYPED,HELD,C_ONLY_HOLDS,HOLD

P="/subtitle/models/proxy/test"


def call(port,prefix,headers,raw,mime="application/json"):
    h=dict(headers)
    if mime is not None:h["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{prefix+P}",method="POST",
                          data=raw,headers=h),timeout=15)
    except HTTPError as err:r=err
    with r:
        return r.status,r.headers.get_content_type(),r.read().decode()


def fingerprint():
    return f.sql("SELECT jsonb_build_array("
                 "(SELECT md5(COALESCE(jsonb_agg(to_jsonb(s) ORDER BY key)::text,'[]')) FROM app_settings s),"
                 "(SELECT count(*) FROM tasks),(SELECT count(*) FROM ai_usage_events))::text")


def main():
    instances=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-model-proxy-typed-http-") as tmp:
            try:
                for i,binary in enumerate((f.RUST,f.C)):
                    root=Path(tmp)/str(i);root.mkdir()
                    instances.extend([f.start(binary,root,db),read.service(binary,root,db)])
                before=fingerprint()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    for raw in EXACT+TYPED:
                        a,b=[call(instances[i][2],prefix,headers,raw) for i in (ri,ci)]
                        assert a[:2]==b[:2] and a[0] in (400,422),(raw,a,b)
                        if raw in EXACT:assert a==b,(raw,a,b)
                        assert fingerprint()==before
                    for raw in HELD+C_ONLY_HOLDS:
                        b=call(instances[ci][2],prefix,headers,raw)
                        assert b==(501,"application/json",HOLD),(raw,b)
                        assert fingerprint()==before
                    for mime in ("text/plain","application/octet-stream"):
                        a,b=[call(instances[i][2],prefix,headers,b"null",mime) for i in (ri,ci)]
                        assert a==b and a[0]==415,(mime,a,b)
                    for mime in ("application/problem+json","application/json; charset=utf-8"):
                        a,b=[call(instances[i][2],prefix,headers,b"null",mime) for i in (ri,ci)]
                        assert a==b and a[0]==422,(mime,a,b)
                    for i in (ri,ci):assert call(instances[i][2],prefix,{},b"null")[0]==401
                    if not prefix:
                        for i in (ri,ci):
                            assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},b"null")[0]==403
                    assert fingerprint()==before
                    print(f"PASS {len(EXACT)} exact literal errors, {len(TYPED)} typed/syntax status+MIME,"
                          f" {len(HELD)+len(C_ONLY_HOLDS)} C-only holds, auth and no data changes {prefix}",flush=True)
            finally:
                for instance in reversed(instances):f.stop(instance)
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],
                                   check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
