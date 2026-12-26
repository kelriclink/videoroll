#!/usr/bin/env python3
"""Actual Rust/C gateway + original Rust SAU intake (router only, no worker).

Run only in an isolated loopback-only network namespace, with the existing
owned PostgreSQL fixture and VR_WITH_SAU_LOGIN_PROXY=ON C API binary. No
browser/noVNC, login/check Worker, real credentials or external network.
"""
from contextlib import ExitStack
from pathlib import Path
import http.client
import json
import subprocess
import tempfile
from unittest.mock import patch
from uuid import uuid4

import source_recovery_differential as f
import sau_direct_intake_fixture as d
import sau_login_start_differential as ledger
import sau_native_read_differential as native
from bilibili_p2_admission_differential import init
from knowledge_canonical_get_differential import namespace_check, PATH
import argparse

PREFIX="/api/v1/settings/publish/social/login-sessions/"
DISABLED={"detail":"conflict: native SAU browser login not explicitly enabled"}


def post(port,path,raw,token,mime="application/json"):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
    h={"Content-Type":mime} if mime else {}
    if token:h["x-videoroll-internal-token"]=token
    try:
        conn.request("POST",path,body=raw,headers=h)
        r=conn.getresponse();data=r.read();kind=r.headers.get_content_type()
        return r.status,kind,json.loads(data) if kind=="application/json" else data
    finally:conn.close()


def stop_owner(owner,root):
    d.stop(owner);d.trace(owner[3],root,d.RUST)


def exercise_disabled(root,db,marker):
    # Both endpoints are actual handlers, but neither has a consumer runtime.
    with ExitStack() as stack:
        owner=d.launch(root,db,marker);stack.callback(stop_owner,owner,root)
        c=native.launch(f.C,root,db);stack.callback(native.stop,c)
        endpoints=((owner[2],d.TOKEN),(c[3],native.TOKEN))
        before=ledger.snapshot()
        for raw in [b'{"account_name":"ok"}',b'["ok"]',b'{"account_name":"","ignored":1}',
                    b'{"account_name":"\\u0000"}']:
            for port,token in endpoints:
                assert post(port,"/login-sessions/invalid-platform",raw,token)==(409,"application/json",DISABLED)
        for raw,status in [(b"{}",422),(b"null",422),(b'{"account_name":1}',422),(b'["a","b"]',422),
                           (b'{"account_name":"a","account_name":"b"}',422),(b"{",400)]:
            for port,token in endpoints:assert post(port,"/login-sessions/douyin",raw,token)[:2]==(status,"text/plain")
        for port,token in endpoints:
            assert post(port,"/login-sessions/douyin",b"{}",None)[0]==401
            assert post(port,"/login-sessions/douyin",b"{}","incorrect")[0]==403
            assert post(port,"/login-sessions/douyin",b"{}",token,"text/plain")[:2]==(415,"text/plain")
        assert ledger.snapshot()==before


def exercise_gateway(root,db,marker):
    with ExitStack() as stack:
        owner=d.launch(root,db,marker,login_start=True);stack.callback(stop_owner,owner,root)
        old=f.env_for
        def env(directory,database):
            result=old(directory,database)
            result.update(VIDEOROLL_V2_SOCIAL_PUBLISHER_URL=f"http://127.0.0.1:{owner[2]}",
                          INTERNAL_API_SECRET=d.SECRET,VIDEOROLL_C_SAU_LOGIN_PROXY="true")
            return result
        stack.enter_context(patch.object(f,"env_for",env))
        ports=[]
        for label,binary in (("rust",f.RUST),("c",f.C)):
            directory=root/label;directory.mkdir()
            instance=f.start(binary,directory,db);stack.callback(f.stop,instance);ports.append(instance[2])
        baseline=ledger.snapshot()
        for raw,status in [(b"null",422),(b"{}",422),(b'[]',422),(b'{"account_name":"a","ignored":0}',422),
                           (b'{"account_name":"a","account_name":"b"}',422),(b"{",400)]:
            assert all(post(p,PREFIX+"douyin",raw,f.TOKEN)[:2]==(status,"text/plain") for p in ports)
        for platform,raw,expected in [("DOUYIN",b'{"account_name":"ok"}',"unsupported SAU platform"),
                                      ("douyin",b'{"account_name":"  "}',"invalid SAU account name"),
                                      ("douyin",b'{"account_name":"a\\u0000b"}',"invalid SAU account name")]:
            assert all(post(p,PREFIX+platform,raw,f.TOKEN)==(400,"application/json",{"detail":"invalid input: "+expected}) for p in ports)
        for p in ports:
            assert post(p,PREFIX+"douyin",b'{"account_name":"x"}',None)[0]==401
            assert post(p,PREFIX+"douyin",b'{"account_name":"x"}',f.TOKEN,"text/plain")[:2]==(415,"text/plain")
        assert ledger.snapshot()==baseline
        rows=[]
        for p in ports:
            before=ledger.snapshot();out=post(p,PREFIX+"douyin",b'["  local_fixture  "]',f.TOKEN)
            assert out[:2]==(200,"application/json"),out
            after=ledger.snapshot()
            # Global exclusivity conflict with the newly admitted pending row.
            pair=[post(other,PREFIX+"xiaohongshu",b'{"account_name":"other"}',f.TOKEN) for other in ports]
            assert pair==[(409,"application/json",{"detail":"conflict: conflict: another browser login session is already active"})]*2,pair
            assert ledger.snapshot()==after
            rows.append(ledger.check_success(before,after,(out[0],out[2]),"douyin","local_fixture",None))
        assert rows[0]==rows[1]
        assert ledger.snapshot()==baseline
        print("PASS actual local Rust admission through both gateway implementations, exact conflict and no extra row",flush=True)


def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.add_argument("--parent-netns",required=True)
    a=ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-",dir="/tmp") as tmp:
        root=Path(tmp);namespace_check({"PATH":PATH,"HOME":str(root)},a.parent_netns)
        try:
            db=init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            exercise_disabled(root,db,marker)
            exercise_gateway(root,db,marker)
        finally:
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)


if __name__=="__main__":main()
