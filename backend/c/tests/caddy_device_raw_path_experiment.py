#!/usr/bin/env python3
"""Test-only scoped Caddy ingress exceptions for device and platform parameters.

Requires the separately reviewed caddy_raw_path_ingress_experiment.py from
f14cf1d and once-decoded device handler from 24a5cd7. Reuses private namespace,
real disposable C/Postgres and HTTP/1.1+HTTP/2 harness. This does NOT permit
encoded slash globally or in the device catchall. Slash-bearing encoded
device IDs remain an explicit compatibility blocker; no production config.
"""
import json
import os
import subprocess
from urllib.parse import quote
from uuid import uuid4

import caddy_raw_path_ingress_experiment as base
import source_recovery_differential as fixture


def platform_policy():
    # Each case-sensitive enum letter can be literal or its exact escaped
    # ASCII octet. This cannot introduce any separator, dot or static alias.
    def escaped_word(word):
        return "".join("(?:"+c+"|%"+"".join(f"[{x}{x.upper()}]" if x.isalpha() else x for x in f"{ord(c):02x}")+")" for c in word)
    words="|".join(escaped_word(p) for p in ("bilibili","douyin","xiaohongshu","kuaishou"))
    pattern=r"^/api/v1/settings/publish/platforms/(?:(?:"+words+r"))(?:\?.*)?$"
    return '{method} == "PUT" && {http.request.orig_uri}.matches(r"'+pattern+'")'


def caddyfile(socket_path, upstream_port):
    general=("!{http.request.orig_uri}.matches(r'"+base.raw_path_pattern()+"') || "
             "{http.request.orig_uri}.matches(r'^[^?]*/\\.+(?:/|\\?|$)')")
    # Exactly the public browser route and canonical worker UUID lexical
    # form (raw or hex/hyphen escaped). Never accept a wildcard route alias.
    hexchar=r"(?:[0-9a-fA-F]|%(?:3[0-9]|4[1-6]|6[1-6]))"
    dash=r"(?:-|%2[dD])"
    worker=dash.join(hexchar*n for n in (8,4,4,4,12))
    prefix="^/api/v1/render-management/workers/"+worker+"/devices/"
    escaped=r"%[0-9a-fA-F][0-9a-fA-F]"
    # Only single-segment URI data, JS encodeURIComponent-compatible. Reject
    # leading encoded/literal dot in this exception, because LWS can enter
    # a dot-normalizer before decoding even a question mark.
    first="(?:[A-Za-z0-9_~!()*:'@-]|"+escaped+")"
    remainder="(?:[A-Za-z0-9._~!()*:'@-]|"+escaped+")*"
    raw_device=prefix+first+remainder+r"(?:\?.*)?$"
    device=(
        '{method} == "PATCH" && {http.request.orig_uri}.matches(r"'+raw_device+'") && '
        '!{http.request.orig_uri}.matches(r"(?i)^[^?]*(?:%2f|%5c|%0[0-9a-f]|%1[0-9a-f]|%7f)") && '
        '!{http.request.orig_uri}.matches(r"(?i)'+prefix+'%2e")'
    )
    policy="("+general+") && !("+device+") && !("+platform_policy()+")"
    return f"""{{
 admin off
 auto_https off
 servers {{
   protocols h1 h2c
 }}
}}
http://localhost:12345 {{
 bind unix/{socket_path}
 route {{
   @bad expression `{policy}`
   respond @bad "invalid raw path" 400
   reverse_proxy 127.0.0.1:{upstream_port}
 }}
}}
"""


def patch(sock, protocol, path, *, auth=True):
    cmd=["curl","--noproxy","*","--silent","--show-error","--max-time","8","--globoff","--path-as-is",
         "--unix-socket",str(sock),"--http2-prior-knowledge" if protocol=="2" else "--http1.1",
         "--request","PATCH","--header","Content-Type: application/json","--data-binary",'{"enabled":false}',
         "--write-out","\n%{http_code} %{http_version}"]
    if auth:
        cmd += ["--header","x-videoroll-v2-internal-token: "+fixture.TOKEN]
    cmd += ["http://localhost"+path]
    raw=subprocess.check_output(cmd,text=True)
    body,status=raw.rsplit("\n",1)
    code,http_version=status.split()
    assert http_version==("2" if protocol=="2" else "1.1"),(path,status)
    return int(code),body


def run_device_cases(root):
    sock=root/"gate.sock"
    worker=str(uuid4())
    ids=["qsv:intel","software:cpu","nvidia:GPU-12345678-1234-1234-1234-123456789abc",
         "qsv%3Aintel","qsv%2Fintel","literal%","设备 % 测试","gpu?# +&;","linux:/dev/dri/renderD128"]
    resources=json.dumps({"devices":[{"id":value} for value in ids]},ensure_ascii=False)
    fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,last_seen_at,resources,labels)
       VALUES('{worker}','caddy-device','Fixture','linux','2099-01-01T00:00:00Z',
         '{resources}'::jsonb,'{{}}')""")
    root_path=f"/api/v1/render-management/workers/{worker}"
    path=root_path+"/devices/"
    def labels():
        return json.loads(fixture.sql(f"SELECT labels::text FROM render_workers WHERE id='{worker}'"))
    def snapshot():
        return fixture.sql(f"SELECT to_jsonb(w)::text FROM render_workers w WHERE id='{worker}'")
    for protocol in ("1.1","2"):
        for value in ids[:-1]:
            fixture.sql(f"UPDATE render_workers SET labels='{{}}' WHERE id='{worker}'")
            uri=path+quote(value,safe="~!*'()-.")+"?probe=%2F..%2F%3F"
            code,body=patch(sock,protocol,uri)
            assert code==200,(protocol,value,code,body)
            assert labels()=={"disabled_render_device_ids":[value]},(protocol,value,labels())
        # Raw literal slash in catchall is safe if no path normalization;
        # this is different from the browser's percent-encoded slash form,
        # which remains intentionally blocked. Never broaden global gate.
        fixture.sql(f"UPDATE render_workers SET labels='{{}}' WHERE id='{worker}'")
        code,body=patch(sock,protocol,path+"linux:/dev/dri/renderD128")
        assert code==200,(protocol,code,body)
        assert labels()=={"disabled_render_device_ids":[ids[-1]]}
        before=snapshot()
        for raw in (
            quote(ids[-1],safe=""),"qsv%2Fintel","..%3Fencoded","%2e%2E%3Fencoded",
            "%2F..%2Fqsv%3Aintel","..%2F..%2F"+worker,"qsv%5Cintel","qsv%00intel",
            "qsv%01intel","%2F%2Fqsv%3Aintel","%7Fid"):
            code,body=patch(sock,protocol,path+raw)
            assert code==400,(protocol,raw,code,body)
            assert snapshot()==before,(protocol,raw)
        # Static route prefix may not be encoded, and the exception cannot
        # be used with the wrong method or outside this exact route.
        code,body=patch(sock,protocol,root_path+"/%64evices/qsv%3Aintel")
        assert code==400,(protocol,code,body)
        assert base.query(sock,protocol,path+"qsv%3Aintel","GET")[0]==400
        assert patch(sock,protocol,path+"qsv%3Aintel",auth=False)[0]==401
        assert snapshot()==before
        print(f"PASS HTTP/{protocol} scoped device gate: 8 encoded single-segment IDs exact, percent distinction, real raw catchall slash, all 11 encoded separator/control/dot cases fail closed; prefix/method/auth fenced",flush=True)


def run_platform_cases(root):
    sock=root/"gate.sock"
    prefix="/api/v1/settings/publish/platforms/"
    platforms=("bilibili","douyin","xiaohongshu","kuaishou")
    def snapshot():
        return fixture.sql("SELECT to_jsonb(s)::text FROM app_settings s WHERE key='publish.platforms'")
    def put(protocol, path, enabled=False, auth=True, method="PUT"):
        cmd=["curl","--noproxy","*","--silent","--show-error","--max-time","8","--globoff","--path-as-is",
             "--unix-socket",str(sock),"--http2-prior-knowledge" if protocol=="2" else "--http1.1",
             "--request",method,"--header","Content-Type: application/json","--data-binary",json.dumps({"enabled":enabled}),
             "--write-out","\n%{http_code} %{http_version}"]
        if auth:
            cmd += ["--header","x-videoroll-v2-internal-token: "+fixture.TOKEN]
        raw=subprocess.check_output(cmd+["http://localhost"+path],text=True)
        body,status=raw.rsplit("\n",1)
        code,http_version=status.split()
        assert http_version==("2" if protocol=="2" else "1.1")
        return int(code),body
    for protocol in ("1.1","2"):
        fixture.sql("DELETE FROM app_settings WHERE key='publish.platforms'")
        version=0
        for platform in platforms:
            for raw in (platform, f"%{ord(platform[0]):02x}"+platform[1:],
                        "".join(f"%{ord(c):02x}" for c in platform),
                        "".join(f"%{ord(c):02X}" for c in platform)):
                code,body=put(protocol,prefix+raw+"?ignored=%2F..%2F%3F")
                assert code==200,(protocol,raw,code,body)
                version+=1
                expected={p:False for p in platforms}
                assert json.loads(body)=={"platforms":expected},(protocol,raw,body)
                stored=json.loads(snapshot())
                assert stored["version"]==version and stored["value_json"]==expected,stored
        before=snapshot()
        for invalid in ("%42ilibili","%62ili%2562ili","%62ilibili%2F","%2e%2e/bilibili","%62ilibili%3Fignored","%62ilibili%00","%62ilibili%5c","%62ilibili/../bilibili"):
            code,body=put(protocol,prefix+invalid)
            assert code==400,(protocol,invalid,code,body)
            assert snapshot()==before
        assert put(protocol,"/api/v1/settings/publish/%70latforms/%62ilibili")[0]==400
        assert put(protocol,prefix+"%62ilibili",method="POST")[0]==400
        assert put(protocol,prefix+"%62ilibili",auth=False)[0]==401
        assert put(protocol,prefix+"%64ouyin",enabled=True)[0]==409
        assert snapshot()==before
        print(f"PASS HTTP/{protocol} typed platform gate: 16 allowed forms, 8 malformed paths, encoded static prefix, wrong method, auth and SAU conflict; exact persisted versions",flush=True)


def main():
    # Base experiment's main starts its own helper file in a new network
    # namespace; env is passed to that C backend. Enable only disposable
    # legacy worker control to exercise actual label mutations.
    old_env=fixture.env_for
    orig_gateway=base.assert_gateway
    fixture.env_for=lambda root,db:dict(old_env(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="true")
    base.caddyfile=caddyfile
    def both(root,task):
        orig_gateway(root,task)
        run_device_cases(root)
        run_platform_cases(root)
    base.assert_gateway=both
    try:
        base.main()
    finally:
        fixture.env_for=old_env


if __name__=="__main__":
    main()
