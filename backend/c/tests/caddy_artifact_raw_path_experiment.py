#!/usr/bin/env python3
"""Test-only explicit ingress admission for generated render artifact roles.

No external service. Uses the original private network namespace/base tests,
scoped device/platform policies and actual Rust comparison in a disposable PG.
RenderSpec.role is String, not an enum: unknown encoded legacy spec roles are
not covered by this conservative extension and remain a cutover blocker.
"""
import hashlib
import json
from pathlib import Path
import secrets
import subprocess
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import caddy_raw_path_ingress_experiment as base
import caddy_device_raw_path_experiment as scoped
import source_recovery_differential as fixture

ROLES=("input", "ass", "srt", "audio")


def artifact_policy():
    def escaped_word(word):
        return "".join("(?:"+c+"|%"+"".join(f"[{x}{x.upper()}]" if x.isalpha() else x for x in f"{ord(c):02x}")+")" for c in word)
    hexchar=r"(?:[0-9a-fA-F]|%(?:3[0-9]|4[1-6]|6[1-6]))"
    uuid=r"(?:-|%2[dD])".join(hexchar*n for n in (8,4,4,4,12))
    words="|".join(escaped_word(p) for p in ROLES)
    pattern=r"^(?:/api)?/render-workers/v1/executions/"+uuid+r"/artifacts/(?:"+words+r")(?:\?.*)?$"
    return '{method} == "GET" && {http.request.orig_uri}.matches(r"'+pattern+'")'


def caddyfile(socket_path, port):
    original=scoped.caddyfile(socket_path,port)
    # Extend only the existing rejection expression; no route/proxy rewrite.
    anchor='`\n   respond @bad'
    assert original.count(anchor)==1
    return original.replace(anchor,' && !('+artifact_policy()+')'+anchor)


def run_artifacts(root):
    root=Path(root)
    token=secrets.token_hex(32)
    outsider=secrets.token_hex(32)
    task,flow,job,execution,worker,other=map(str,(uuid4() for _ in range(6)))
    roles=ROLES+("custom:legacy", "in/put")
    contents={role:bytes((i+j)%256 for j in range(128)) for i,role in enumerate(roles)}
    files=root/"artifact-fixture"
    files.mkdir()
    artifacts=[]
    for i,role in enumerate(roles):
        key=f"artifact-fixture/{i}.bin"
        data=contents[role]
        (root/key).write_bytes(data)
        artifacts.append(dict(role=role,storage_key=key,size_bytes=len(data),sha256=hashlib.sha256(data).hexdigest(),download_url=f"/render-workers/v1/executions/{execution}/artifacts/{role}"))
    spec=dict(schema_version=1,render_job_id=job,task_id=task,mode="dub_burn_in",request={},artifacts=artifacts)
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','subtitle_ready','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{flow}','{task}',1,'running','render');
        INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state) VALUES('{job}','{task}','{flow}',1,'render','{job}','awaiting');
        INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash) VALUES
        ('{worker}','artifact-owner','Fixture','linux','{hashlib.sha256(token.encode()).hexdigest()}'),
        ('{other}','artifact-other','Fixture','linux','{hashlib.sha256(outsider.encode()).hexdigest()}');
        INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,worker_id,state,attempt,mode,lease_until,render_spec)
        VALUES('{execution}','{job}','{task}','{flow}','{worker}','running',1,'dub_burn_in',now()+interval '30 minutes',{fixture.literal(json.dumps(spec))}::jsonb);""")
    dbport=fixture.sh("docker","port",fixture.CONTAINER,"5432/tcp").splitlines()[0].rsplit(":",1)[1]
    db=f"postgresql://postgres:{fixture.PASSWORD}@127.0.0.1:{dbport}/postgres"
    rust=fixture.start(fixture.RUST,root,db)
    keys=("content-type","accept-ranges","content-length","content-range","x-content-type-options")
    def rust_request(path, credential=token, range_value=None):
        headers={"Authorization":"Bearer "+credential} if credential else {}
        if range_value is not None: headers["Range"]=range_value
        try:
            response=urlopen(Request(f"http://127.0.0.1:{rust[2]}"+path,headers=headers),timeout=8)
        except HTTPError as error:
            response=error
        with response:
            return response.status, response.read(), {k:response.headers.get(k) for k in keys}
    def gate_request(proto,path,credential=token,range_value=None,method="GET"):
        output=root/"artifact.headers"
        cmd=["curl","--noproxy","*","--silent","--show-error","--max-time","8","--globoff","--path-as-is",
             "--unix-socket",str(root/"gate.sock"),"--http2-prior-knowledge" if proto=="2" else "--http1.1",
             "--request",method,"--dump-header",str(output),"--write-out","\n%{http_code} %{http_version}"]
        if credential: cmd += ["--header","Authorization: Bearer "+credential]
        if range_value is not None: cmd += ["--header","Range: "+range_value]
        raw=subprocess.check_output(cmd+["http://localhost"+path])
        body,status=raw.rsplit(b"\n",1)
        code,http_version=status.decode().split()
        assert http_version==("2" if proto=="2" else "1.1")
        headers={k.strip().lower():v.strip() for line in output.read_text().splitlines() if ":" in line for k,v in (line.split(":",1),)}
        return int(code),body,{k:headers.get(k) for k in keys}
    def exact(proto,path,credential=token,range_value=None,expected=200):
        a=rust_request(path,credential,range_value); b=gate_request(proto,path,credential,range_value)
        if expected in (200,206):
            assert a==b and a[0]==expected,(proto,path,a,b)
        else:
            assert a[0]==b[0]==expected and json.loads(a[1])==json.loads(b[1]),(proto,path,a,b)
        return b
    def state():
        return fixture.sql(f"SELECT to_jsonb(e)::text FROM vr2_render_executions e WHERE id='{execution}'")
    try:
        for proto in ("1.1","2"):
            for alias in ("/render-workers/v1","/api/render-workers/v1"):
                prefix=f"{alias}/executions/{execution}/artifacts/"
                before=state()
                for role in ROLES:
                    for form in (role,f"%{ord(role[0]):02x}"+role[1:],"".join(f"%{ord(c):02X}" for c in role)):
                        path=prefix+form+"?ignored=%2F..%2F%3F"
                        result=exact(proto,path)
                        assert result[1]==contents[role]
                        assert exact(proto,path,range_value="bytes=2-8",expected=206)[1]==contents[role][2:9]
                path=prefix+"%69nput"
                exact(proto,path,credential="",expected=401)
                exact(proto,path,credential=outsider,expected=401)
                exact(proto,path,range_value="bytes=500-",expected=400)
                exact(proto,prefix+"missing",expected=404)
                # Arbitrary stored role is not an enum; preserve ordinary literal
                # forms but document conservative denial for encoded new domains.
                assert exact(proto,prefix+"custom:legacy")[1]==contents["custom:legacy"]
                assert rust_request(prefix+"custom%3Alegacy")[1]==contents["custom:legacy"]
                assert gate_request(proto,prefix+"custom%3Alegacy")[0]==400
                assert rust_request(prefix+"in%2Fput")[1]==contents["in/put"]
                for bad in ("in%2Fput","%69nput%3Fjunk","%69nput%00","%69nput%5c","%49nput","%2E%2E/input","in%2570ut"):
                    assert gate_request(proto,prefix+bad)[0]==400,(proto,bad)
                assert gate_request(proto,prefix.replace("/artifacts/","/%61rtifacts/")+"%69nput")[0]==400
                assert gate_request(proto,path,method="POST")[0]==400
                assert state()==before
                fixture.sql(f"UPDATE vr2_render_executions SET lease_until=now()-interval '1 minute' WHERE id='{execution}'")
                expired=state()
                exact(proto,path,expected=409)
                assert state()==expired
                fixture.sql(f"UPDATE vr2_render_executions SET lease_until=now()+interval '30 minutes' WHERE id='{execution}'")
                print(f"PASS HTTP/{proto} {alias} typed role: 12 URI forms exact full+Range transfer, owner and lease fence, malformed structural paths denied; arbitrary encoded role blocker verified",flush=True)
    finally:
        fixture.stop(rust)


def main():
    # Use original, device and platform policies together. The test backend
    # remains in a separate network namespace and is unreachable directly.
    old_env=fixture.env_for
    original=base.assert_gateway
    fixture.env_for=lambda root,db:dict(old_env(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="true")
    base.caddyfile=caddyfile
    def all_cases(root,task):
        original(root,task)
        scoped.run_device_cases(root)
        scoped.run_platform_cases(root)
        run_artifacts(root)
    base.assert_gateway=all_cases
    try:
        base.main()
    finally:
        fixture.env_for=old_env


if __name__=="__main__":
    main()
