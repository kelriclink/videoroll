#!/usr/bin/env python3
"""Isolated Rust/C native-engine PUT pre-effect rejection comparison.

Original Rust is called ONLY for invalid requests: valid native controls
always modify the actual control/process state. C-only well-typed holds are
checked separately. No Worker, systemctl, model, or provider is invoked.
"""
import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import shutil
import stat
import tempfile

from dubbing_control_uncertain_differential import OwnedFixture, start_api, stop_api
from knowledge_canonical_get_differential import namespace_check, PATH

ROUTE="/api/v1/settings/dubbing/native"
HOLD={"detail":"C native dubbing engine control is not enabled"}
TYPED=[(b"null",422),(b"{}",422),(b"[]",422),(b"{",400),
       (b'{"enabled":false,}',400),(b'{"enabled":0}',422),
       (b'{"enabled":null}',422),(b'{"enabled":false,"restart":null}',422),
       (b'{"enabled":false,"resident":1}',422),(b'{"enabled":false,"model":true}',422),
       (b'{"enabled":false,"ena\\u0062led":true}',422),
       (b'[false,"bad"]',422),(b'[false,null,0]',422),(b'[false,null,false,1]',422)]


def call(port, token, body, mime="application/json", auth=True):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
    headers={"Content-Type":mime} if mime is not None else {}
    if auth:headers["x-videoroll-v2-internal-token"]=token
    try:
        conn.request("PUT",ROUTE,body=body,headers=headers)
        res=conn.getresponse();raw=res.read();typ=res.headers.get_content_type()
        return res.status,typ,json.loads(raw) if typ=="application/json" else raw
    finally:conn.close()


def fingerprint(f):
    # Includes all actual admission/config tables touched by configure_native.
    return f.sql("SELECT jsonb_build_array("
                 "(SELECT md5(COALESCE(jsonb_agg(to_jsonb(s) ORDER BY key)::text,'[]')) FROM app_settings s),"
                 "(SELECT count(*) FROM dubbing_jobs),(SELECT count(*) FROM vr2_jobs),"
                 "(SELECT count(*) FROM tasks),(SELECT count(*) FROM workflow_events))::text")


def exercise(rust, c, token, echo, f):
    before=fingerprint(f)
    for raw,status in TYPED:
        a,b=[call(p,token,raw) for p in (rust,c)]
        assert a[:2]==b[:2]==(status,"text/plain"),(raw,a,b)
    # All these requests are deterministic errors before any path resolution,
    # install checks, lock acquisition, DB mutation, IPC or service invocation.
    if echo:
        invalid=[b'{"enabled":true,"resident":false}',b'{"enabled":false,"resident":true}',
                 b'{"enabled":false,"restart":true}',b'{"enabled":false,"model":"2B"}',
                 b'[true,false]',b'[false,null,true]',b'[false,null,false,"unknown"]']
        detail="invalid input: invalid Index-Echo service control"
    else:
        invalid=[b'{"enabled":true,"model":"9B"}',b'{"enabled":false,"model":""}',
                 b'{"enabled":false,"model":"2B","ignored":[1e1000]}',
                 b'[true,null,false,"2B"]',b'[false,true,true,"unknown"]']
        detail="invalid input: model selection requires Index-Echo"
    for raw in invalid:
        a,b=[call(p,token,raw) for p in (rust,c)]
        assert a==b==(400,"application/json",{"detail":detail}),(raw,a,b)
    for mime in (None,"text/plain","application/octet-stream"):
        a,b=[call(p,token,b"{}",mime) for p in (rust,c)]
        assert a==b and a[:2]==(415,"text/plain"),(mime,a,b)
    for p in (rust,c):assert call(p,token,b"{}",auth=False)[0]==401
    # Do not send these to Rust; they can operate a process or write config.
    held=[b'{"enabled":false}',b'{"enabled":true}',b'[false]',b'[true,null,false,null]']
    if not echo:held += [b'{"enabled":false,"resident":true,"restart":true}',b'[true,false]']
    else:held += [b'{"enabled":true,"model":"unknown"}'] # model validation is installation-dependent
    for raw in held:assert call(c,token,raw)==(501,"application/json",HOLD),raw
    assert fingerprint(f)==before
    print(f"PASS engine={echo}: {len(TYPED)} typed status and MIME, {len(invalid)} exact semantic errors, {len(held)} C-only holds; no ledger changes",flush=True)


def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        ap.add_argument("--"+lang,type=Path,required=True);ap.add_argument("--"+lang+"-sha256",required=True)
    a=ap.parse_args();bins=[a.rust.resolve(strict=True),a.c.resolve(strict=True)]
    def hashes():
        for binary,digest in zip(bins,(a.rust_sha256,a.c_sha256)):
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==digest
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-engine-preflight-",dir="/tmp"));identity=root.lstat()
    env={"PATH":PATH,"HOME":str(root)};namespace_check(env,a.parent_netns)
    f=OwnedFixture(root,env);instances=[];completed=False;stop_uncertain=False
    try:
        f.init()
        for echo in (False,True):
            pair=[]
            for engine,binary in zip(("rust","c"),bins):
                label=engine+("-echo" if echo else "-youdub")
                # Explicit non-production native path; Echo runtime deliberately
                # absent, and no readiness/install file or configured command.
                runtime=root/label/"held-runtime"
                start_api(binary,label,f,instances,{"VIDEOROLL_V2_DUBBING_BACKEND":"index-echo" if echo else "youdub",
                    "VIDEOROLL_YOUDUB_RUNTIME":str(runtime),"VIDEOROLL_V2_YOUDUB_RUNTIME":str(runtime),
                    "VIDEOROLL_V2_YOUDUB_PYTHON":"/bin/false",
                    "VIDEOROLL_V2_YOUDUB_BRIDGE":"/bin/false"})
                pair.append(instances[-1])
            exercise(pair[0][2],pair[1][2],f.token,echo,f)
            for inst in reversed(pair):
                instances.remove(inst)
                try:stop_api(inst,f)
                except BaseException:
                    stop_uncertain=True;raise
            for engine in ("rust","c"):
                assert not (root/(engine+("-echo" if echo else "-youdub"))/"held-runtime").exists()
        completed=True
    finally:
        failures=[]
        for inst in reversed(instances):
            try:stop_api(inst,f)
            except BaseException as err:failures.append(err)
        try:
            f.close();assert f.inspect() is None
        except BaseException as err:failures.append(err)
        try:
            final=root.lstat()
            assert stat.S_ISDIR(final.st_mode) and (final.st_dev,final.st_ino,final.st_uid)==(identity.st_dev,identity.st_ino,identity.st_uid)
            hashes()
        except BaseException as err:failures.append(err)
        if failures:raise failures[0]
        if completed and not stop_uncertain:shutil.rmtree(root)
        else:print("PRIVATE_FIXTURE_TRACE_RETAINED",flush=True)


if __name__=="__main__":main()
