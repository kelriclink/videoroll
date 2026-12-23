#!/usr/bin/env python3
"""Isolated real Rust/C URI routing safety regression, not full raw-path parity.

Default: assert decoded question marks cannot dispatch truncated routes, and
literal query parsing, public/authorized routes and fake SAU/worker operations
still work. --require-raw-path-fidelity separately checks the known lower-level
LWS encoded separator/dot normalization cutover blocker; this gate currently
fails and must pass before production use. All writes use disposable rows.
"""
import argparse
import http.client
import json
from pathlib import Path
import subprocess
import tempfile
import threading
from uuid import uuid4

import source_recovery_differential as fixture
from social_accounts_differential import Sidecar, mode, env_with, SESSION_PATH, SESSION_ID, SESSION_UPSTREAM, TOKEN


def call(port, path, method="GET", *, auth=True, body=None):
    headers = {"x-videoroll-v2-internal-token": fixture.TOKEN} if auth else {}
    if body is not None:
        headers["Content-Type"] = "application/json"
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        connection.request(method, path, body=body, headers=headers)
        response = connection.getresponse()
        media = response.getheader("Content-Type")
        raw = response.read()
        payload = json.loads(raw) if media == "application/json" else raw
        return response.status, media, payload
    except http.client.RemoteDisconnected:
        return None, None, b""
    finally:
        connection.close()


def task_snapshot(task):
    return fixture.sql(f"SELECT to_jsonb(t)::text FROM tasks t WHERE id='{task}'")


def task_state(task):
    return fixture.sql(f"SELECT status::text FROM tasks WHERE id='{task}'")


def source_snapshot(source):
    return fixture.sql(f"SELECT to_jsonb(y)::text FROM youtube_sources y WHERE id='{source}'")


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--require-raw-path-fidelity", action="store_true",
                        help="run the blocking LWS normalization mutation acceptance gate instead")
    args=parser.parse_args()
    sidecar=Sidecar()
    thread=threading.Thread(target=sidecar.serve_forever,daemon=True)
    thread.start()
    old_env=fixture.env_for
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-decoded-path-diff-") as directory:
            root=Path(directory)
            fixture.env_for=env_with(old_env,f"http://127.0.0.1:{sidecar.server_port}",work=root/"empty-workdir")
            instances=[]
            try:
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                ports=[p[2] for p in instances]
                task,other,source=(str(uuid4()) for _ in range(3))
                fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
                    VALUES('{task}','local','own','downloaded','python'),('{other}','local','own','downloaded','python');
                    INSERT INTO youtube_sources(id,source_type,source_id,source_url,enabled)
                    VALUES('{source}','channel','UCaaaaaaaaaaaaaaaaaaaaaa','https://www.youtube.com/channel/UCaaaaaaaaaaaaaaaaaaaaaa',true)""")
                task_path=f"/api/v1/tasks/{task}"
                source_path=f"/api/v1/youtube/sources/{source}"
                if args.require_raw_path_fidelity:
                    # This production cutover gate intentionally fails until raw
                    # path validation before LWS normalization is implemented.
                    failures=[]
                    for tail in ("%2Factions%2Fstop","/actions%2Fstop","/actions/stop/../stop",
                                 "/actions/./stop"):
                        for index,port in enumerate(ports):
                            fixture.sql(f"UPDATE tasks SET status='downloaded',stopped_status=NULL WHERE id='{task}'")
                            reply=call(port,task_path+tail,"POST")
                            state=task_state(task)
                            if state!="downloaded" or reply[0] is None or reply[0]<400:
                                failures.append((("Rust","C")[index],tail,reply[0],state))
                    assert not failures, "BLOCKED production cutover: raw path normalized into valid mutation: "+repr(failures)
                    return
                auth_routes=("/api/v1/settings/review","/api/v1/auth/status",
                             "/api/v1/tasks","/api/v1/settings/api")
                public_routes=("/health","/ready","/render-workers/v1/protocol",
                               "/api/render-workers/v1/protocol")
                for path in auth_routes+public_routes:
                    canonical=[call(port,path) for port in ports]
                    assert canonical[0]==canonical[1] and canonical[0][0]==200,(path,canonical)
                    assert [call(port,path+"?ignored=1&another=2") for port in ports]==canonical
                    for tail in ("%3Fignored=1","%23fragment","%253Fignored=1"):
                        rejected=[call(port,path+tail) for port in ports]
                        assert all(item[0] is not None and item[0]>=400 for item in rejected),(path,tail,rejected)
                print("PASS static settings, task list, public auth status, health/ready, native+legacy worker protocol with separate true query; encoded ?/#/double escaped path rejected",flush=True)

                # Query values are not just ignored: real limit semantics still apply.
                data=[call(port,"/api/v1/tasks?limit=1") for port in ports]
                assert data[0]==data[1] and len(data[0][2])==1
                bad_limit=[call(port,task_path+"/publish_batches?limit=0") for port in ports]
                assert bad_limit[0]==bad_limit[1]==(400,"application/json",{"detail":"invalid input: limit must be between 1 and 100"})
                for key,suffix in ((b"id",""),(b"id","/assets"),(b"task_id","/publish_batches"),
                                   (b"id","/youtube_download_progress"),(b"id","/publish_meta")):
                    for value in ("bad%3Fabc",task+"%3Fjunk",task+"%23junk",task+"%253Fjunk"):
                        path="/api/v1/tasks/"+value+suffix
                        rust,c=[call(port,path) for port in ports]
                        assert rust==c and rust[:2]==(400,"text/plain; charset=utf-8"),(path,rust,c)
                        assert rust[2].startswith(b"Invalid URL: Cannot parse `"+key+b"`")
                        assert [call(port,path,auth=False) for port in ports]==[(401,"application/json",{"detail":"not authorized"})]*2
                nul_path=task_path+"%00junk/publish_batches"
                rust,c=[call(port,nul_path) for port in ports]
                assert rust[0]==400 and c[0] is None,(rust,c)
                print("PASS exact decoded Path errors retain original route/key, auth order, true query limit; NUL fails closed",flush=True)

                before=[task_snapshot(task),task_snapshot(other)]
                for path in (task_path+"/actions/stop%3Fjunk",task_path+"/actions/stop%23junk",
                             task_path+"/actions/stop%00junk",task_path+"/actions/stop%253Fjunk",
                             task_path+"%3Fjunk/actions/stop",
                             "/api/v1/tasks/actions/stop_all%3Fjunk"):
                    replies=[call(port,path,"POST") for port in ports]
                    assert all(r[0] is None or r[0]>=400 for r in replies),(path,replies)
                    assert before==[task_snapshot(task),task_snapshot(other)],(path,replies)
                for port in ports:
                    assert call(port,task_path+"/actions/stop?ignored=1","POST")[0]==200
                    assert task_state(task)=="canceled" and task_state(other)=="downloaded"
                    assert call(port,task_path+"/actions/resume?ignored=1","POST")[0]==200
                    assert task_state(task)=="downloaded"
                print("PASS no task mutation for malformed single/bulk stop URI; true query stop/resume state transitions",flush=True)

                before=source_snapshot(source)
                for method,body in (("PATCH",b'{"enabled":false}'),("DELETE",None)):
                    for tail in ("%3Fjunk","%23junk","%00junk","%253Fjunk"):
                        replies=[call(port,source_path+tail,method,body=body) for port in ports]
                        assert all(r[0] is None or r[0]>=400 for r in replies),(method,tail,replies)
                        assert source_snapshot(source)==before,(method,tail,replies)
                for port in ports:
                    assert call(port,source_path+"?ignored=1","PATCH",body=b'{"enabled":false}')[0]==200
                    assert fixture.sql(f"SELECT enabled::text FROM youtube_sources WHERE id='{source}'")=="false"
                    fixture.sql(f"UPDATE youtube_sources SET enabled=true WHERE id='{source}'")
                print("PASS no source mutation for decoded malformed PATCH/DELETE UUID; true query PATCH works",flush=True)

                # Existing SAU login-session UUID checks must remain intact after
                # removing the special-case global path truncation exception.
                expected={"id":SESSION_ID,"state":"fixture"}
                mode(sidecar,200,expected)
                for method in ("GET","DELETE"):
                    for tail in ("","?path=/accounts&platform=evil"):
                        before=len(sidecar.wire_requests)
                        replies=[call(port,SESSION_PATH+SESSION_ID+tail,method) for port in ports]
                        assert replies==[(200,"application/json",expected)]*2,replies
                        assert sidecar.wire_requests[before:]==[(method,SESSION_UPSTREAM,TOKEN,b"")]*2
                    before=len(sidecar.wire_requests)
                    for tail in ("%3Fpath=accounts","%23fragment","%00junk","%2Fextra","%253Fjunk"):
                        replies=[call(port,SESSION_PATH+SESSION_ID+tail,method) for port in ports]
                        assert all(r[0] is None or r[0]>=400 for r in replies),(method,tail,replies)
                    assert len(sidecar.wire_requests)==before
                print("PASS fake SAU GET/DELETE true queries isolated, invalid path sends no wire request",flush=True)

            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
    finally:
        fixture.env_for=old_env
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
        sidecar.shutdown()
        sidecar.server_close()
        thread.join(timeout=2)


if __name__=="__main__":
    main()
