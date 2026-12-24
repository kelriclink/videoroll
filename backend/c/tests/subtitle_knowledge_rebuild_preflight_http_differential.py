#!/usr/bin/env python3
"""Actual dual-entry gate/invalid-only rebuild diagnostic.
Enabled valid Rust requests are never sent; no model invocation or rebuild.
"""
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen

import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_knowledge_rebuild_preflight_differential import (
    EXACT,TYPED,VALID,SEMANTIC,C_ONLY_HOLDS,HOLD,DISABLED)

P="/subtitle/knowledge/rebuild-embeddings"


def call(port,prefix,headers,raw,mime="application/json"):
    h=dict(headers)
    if mime is not None:h["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{prefix+P}",method="POST",
                          data=raw,headers=h),timeout=15)
    except HTTPError as err:r=err
    with r:
        return r.status,r.headers.get_content_type(),r.read().decode()


def fingerprint():
    return f.sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),"
        "(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),"
        "(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM ai_usage_events a),"
        "(SELECT count(*) FROM tasks))::text)")


def main():
    instances=[]
    original=f.env_for
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-rebuild-preflight-") as tmp:
            for gate in ("false","true"):
                f.env_for=lambda r,d:dict(original(r,d),
                    VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
                batch=[]
                try:
                    for i,binary in enumerate((f.RUST,f.C)):
                        root=Path(tmp)/(gate+str(i));root.mkdir()
                        for start in (f.start,read.service):
                            instance=start(binary,root,db)
                            batch.append(instance);instances.append(instance)
                    before=fingerprint()
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        def pair(raw,status,expected=None,mime="application/json"):
                            a,b=[call(batch[i][2],prefix,headers,raw,mime) for i in (ri,ci)]
                            assert a[:2]==b[:2] and a[0]==status,(gate,raw,a,b)
                            if expected is not None:assert a==b==expected,(gate,raw,a,b,expected)
                            assert fingerprint()==before
                            return a,b
                        for raw in EXACT+TYPED:
                            a,b=[call(batch[i][2],prefix,headers,raw) for i in (ri,ci)]
                            assert a[:2]==b[:2] and a[0] in (400,422),(gate,raw,a,b)
                            if raw in EXACT:assert a==b,(raw,a,b)
                            assert fingerprint()==before
                        for raw,msg in SEMANTIC:
                            status,body=(400,msg) if gate=="true" else (409,DISABLED)
                            pair(raw,status,(status,"application/json",body))
                        for raw in VALID:
                            if gate=="false":pair(raw,409,(409,"application/json",DISABLED))
                            else:
                                assert call(batch[ci][2],prefix,headers,raw)==(501,"application/json",HOLD)
                                assert fingerprint()==before
                        for raw in C_ONLY_HOLDS:
                            assert call(batch[ci][2],prefix,headers,raw)==(501,"application/json",HOLD)
                        for mime in ("text/plain","application/octet-stream"):
                            a,b=pair(b"null",415,mime=mime);assert a==b
                        for mime in ("application/problem+json","application/json; charset=utf-8"):
                            a,b=pair(b"null",422,mime=mime);assert a==b
                        for i in (ri,ci):assert call(batch[i][2],prefix,{},b"null")[0]==401
                        if not prefix:
                            for i in (ri,ci):
                                assert call(batch[i][2],prefix,{"x-videoroll-internal-token":"wrong"},b"null")[0]==403
                        assert fingerprint()==before
                        print(f"PASS gate={gate} {len(EXACT)} literal exact, {len(TYPED)} typed statuses,"
                              f" {len(SEMANTIC)} exact precedence, {len(VALID)} valid/default hold,"
                              f" {len(C_ONLY_HOLDS)} near-f64 holds, MIME/auth and no DB changes {prefix}",flush=True)
                finally:
                    for instance in reversed(batch):
                        f.stop(instance)
                        if instance in instances:instances.remove(instance)
    finally:
        f.env_for=original
        for instance in reversed(instances):f.stop(instance)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],
                                   check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
