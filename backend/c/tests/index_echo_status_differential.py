#!/usr/bin/env python3
"""Actual Rust/C Index-Echo status differential in private mount namespaces.

Both processes bind only a synthetic systemctl executable over /usr/bin/systemctl
inside their OWN private user/mount namespace. Verify inode and namespace before
exec; never fall back to actual service. Local fake HTTP healthz, disposable PG18,
no GPU, no model load, no unit control, no production access.
"""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json, os, socket, subprocess, tempfile, threading, time
from uuid import uuid4

import source_recovery_differential as f
from dubbing_status_differential import paired, state, NATIVE, SUMMARY
from http_read_contract_differential import AUTH, compare, exact, json_response, request

REV2="b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea"
REV9="71baf9657268d85049409c857c4a977196ec8bfd"
FAKE=r"""#!/bin/sh
set -eu
test "$#" = 4
test "$1" = show
test "$2" = videoroll-index-echo.service
test "$3" = --property=ActiveState
test "$4" = --value
printf 'show\n' >> "$VR_FAKE_SYSTEMCTL_LOG"
printf '%s\n' "$$" >> "$VR_FAKE_SYSTEMCTL_PID"
s=$(cat "$VR_FAKE_SYSTEMCTL_STATE")
case "$s" in
  error) exit 1 ;;
  timeout) exec sleep 4 ;;
  huge) exec head -c 8192 /dev/zero ;;
  *) printf '  %s\n' "$s" ;;
esac
"""
WRAPPER=r"""set -eu
fake=$1; outer=$2; shift 2
test "$(readlink /proc/self/ns/mnt)" != "$outer"
mount --bind "$fake" /usr/bin/systemctl
test "$(stat -Lc '%d:%i' "$fake")" = "$(stat -Lc '%d:%i' /usr/bin/systemctl)"
exec "$@"
"""

class Mock(BaseHTTPRequestHandler):
    def do_GET(self):
        with self.server.lock:
            self.server.calls.append(self.path)
            status,payload,delay=self.server.mode
        time.sleep(delay)
        self.send_response(status)
        if status==302:self.send_header("Location","/forbidden")
        self.send_header("Content-Length",str(len(payload)))
        self.end_headers()
        try:self.wfile.write(payload)
        except OSError:pass
    def log_message(self,*_):pass

def mode(server,revision=REV2,status=200,delay=0,raw=None,**fields):
    value={"ok":True,"model_revision":revision,"langs":["zh","en"],
           "reserved_bytes":123456789,"allocated_bytes":2345,"peak_allocated_bytes":9876,
           "translator_dtype":"float16","cold_start_seconds":1.25,"last_request_seconds":0.5,
           "successful_requests":7,"failed_requests":2,"secret":"never-return-this"}
    value.update(fields)
    with server.lock:
        server.mode=(status,json.dumps(value).encode() if raw is None else raw,delay)

def start(binary,root,db,env):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    assert port!=18080
    fake=root/"fake-systemctl"
    host_inode=os.stat("/usr/bin/systemctl").st_ino
    assert host_inode!=fake.stat().st_ino
    full=dict(f.env_for(root,db),**env,VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
    log=(root/(binary.name+".log")).open("wb")
    args=["unshare","--user","--map-root-user","--mount","--propagation","private",
          "/bin/sh","-c",WRAPPER,"sh",str(fake),os.readlink("/proc/self/ns/mnt"),str(binary),"api"]
    proc=subprocess.Popen(args,env=full,stdout=log,stderr=log)
    try:
        for _ in range(160):
            assert proc.poll() is None,(binary,(root/(binary.name+".log")).read_text()[-2000:])
            try:
                if request(port,"/health").status==200:
                    assert os.stat("/usr/bin/systemctl").st_ino==host_inode
                    return proc,log,port
            except OSError:pass
            time.sleep(.1)
        raise AssertionError("isolated service start timed out")
    except BaseException:
        f.stop((proc,log,port));raise

def main():
    server=ThreadingHTTPServer(("127.0.0.1",0),Mock)
    server.lock=threading.Lock();server.calls=[]
    mode(server)
    thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-index-echo-status-") as directory:
            root=Path(directory)
            runtime=root/"runtime";runtime.mkdir()
            selection=runtime/"model-selection"
            fake=root/"fake-systemctl";fake.write_text(FAKE);fake.chmod(0o700)
            unit=root/"unit-state";unit.write_text("inactive")
            unit_log=root/"unit-log"
            unit_pid=root/"unit-pid"
            python=root/"python";script=root/"script";upstream=root/"upstream"
            env={"VIDEOROLL_V2_DUBBING_BACKEND":"index-echo",
                "VIDEOROLL_V2_INDEX_ECHO_RUNTIME":str(runtime),
                "VIDEOROLL_V2_INDEX_ECHO_PYTHON":str(python),
                "VIDEOROLL_V2_INDEX_ECHO_SCRIPT":str(script),
                "VIDEOROLL_V2_INDEX_ECHO_UPSTREAM":str(upstream),
                "VIDEOROLL_V2_INDEX_ECHO_MODEL_REVISION":REV2,
                "VIDEOROLL_V2_INDEX_ECHO_URL":f"http://127.0.0.1:{server.server_port}",
                "VR_FAKE_SYSTEMCTL_STATE":str(unit),"VR_FAKE_SYSTEMCTL_LOG":str(unit_log),
                "VR_FAKE_SYSTEMCTL_PID":str(unit_pid)}
            instances=[]
            try:
                for binary in (f.RUST,f.C):instances.append(start(binary,root,db,env))
                ports=[x[2] for x in instances]
                for path in (NATIVE,SUMMARY):exact(ports,path,json_response(401,{"detail":"not authorized"}))
                assert not unit_log.exists() and not server.calls
                paired(ports,engine="index-echo:s2st",installed=False,enabled=True,accepting_jobs=False,
                       active_jobs=0,gpu_loaded=False,service_state="inactive",model="2B")
                unit.write_text("active")
                paired(ports,installed=False,gpu_loaded=None,service_state="active")
                assert not server.calls
                for path in (python,script,upstream):path.touch()
                paired(ports,installed=True,accepting_jobs=True,gpu_loaded=True,resident=True,
                       gpu_reserved_bytes=123456789,translator_dtype="float16",cold_start_seconds=1.25)
                assert server.calls==["/healthz"]*4
                assert "secret" not in paired(ports)
                for unit_state in ("inactive","failed","activating","error"):
                    unit.write_text(unit_state);before=len(server.calls)
                    paired(ports,gpu_loaded=False if unit_state in ("inactive","failed") else None,
                           service_state="unknown" if unit_state=="error" else unit_state,accepting_jobs=False)
                    assert len(server.calls)==before
                unit.write_text("active")
                selection.write_text("  9B\n")
                mode(server,REV9)
                paired(ports,model="9B",model_revision=REV9,accepting_jobs=True)
                selection.write_text("invalid")
                before=len(server.calls)
                paired(ports,installed=False,model="未知",model_revision="",accepting_jobs=False)
                assert len(server.calls)==before
                selection.unlink()
                for fields in ({"ok":False},{"model_revision":REV9},{"langs":["en"]},{"langs":"zh"}):
                    mode(server,**fields);paired(ports,installed=True,accepting_jobs=False,gpu_loaded=None)
                for status in (404,500):
                    mode(server,status=status);paired(ports,accepting_jobs=False,gpu_loaded=None)
                mode(server,raw=b"{bad")
                paired(ports,accepting_jobs=False,gpu_loaded=None)
                # DTO copies these preexisting health metric values without
                # coercing or leaking unrelated keys.
                mode(server,reserved_bytes={"opaque":True},translator_dtype=None)
                paired(ports,gpu_reserved_bytes={"opaque":True},translator_dtype=None)
                mode(server,delay=3.5)
                mark=time.monotonic()
                pair=compare(ports,NATIVE,AUTH)
                assert pair[0]==pair[1] and pair[0].body["gpu_loaded"] is None
                assert 5.5<time.monotonic()-mark<9
                mode(server,raw=b" "* (256*1024+1))
                assert request(ports[1],NATIVE,AUTH).body["gpu_loaded"] is None

                # Reqwest error_for_status rejects >=400, not a valid 302 JSON.
                before=len(server.calls)
                mode(server,status=302)
                paired(ports,accepting_jobs=True,gpu_loaded=True)
                assert server.calls[before:]==["/healthz"]*4
                mode(server)
                f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('dubbing.index_echo.control','{\"state\":\"paused\"}',3)")
                snapshot=state()
                paired(ports,enabled=False,accepting_jobs=False,gpu_loaded=True,resident=True)
                assert state()==snapshot
                f.sql("UPDATE app_settings SET value_json='{\"state\":true}' WHERE key='dubbing.index_echo.control'")
                paired(ports,enabled=True,accepting_jobs=True)
                # Count native awaiting/live/stage only; pending current generation
                # and Python queued are excluded for Index-Echo.
                task,flow,legacy,native=[str(uuid4()) for _ in range(4)]
                f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status) VALUES('{task}','youtube','https://youtu.be/mockfixture','authorized','downloaded');"
                      f"INSERT INTO dubbing_jobs(id,task_id,status,request_json) VALUES('{legacy}','{task}','queued','{{\"model_path\":\"youdub:voxcpm2\"}}');"
                      f"INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state) VALUES('{flow}','{task}',1,'dubbing','paused');"
                      f"INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state) VALUES('{native}','{flow}','{task}','dubbing',1,'fixture:{native}','pending')")
                paired(ports,active_jobs=0,running_jobs=0)
                f.sql(f"UPDATE vr2_jobs SET state='awaiting' WHERE id='{native}'")
                snapshot=state()
                paired(ports,active_jobs=1,running_jobs=1,busy=True)
                assert state()==snapshot
                # C bounded async status with 2 pending HTTP health reads;
                # both must remain pending while unrelated health stays live.
                mode(server,delay=1.3)
                c=ports[1];before=len(server.calls)
                with ThreadPoolExecutor(max_workers=2) as pool:
                    jobs=[pool.submit(request,c,NATIVE,AUTH) for _ in range(2)]
                    deadline=time.monotonic()+3
                    while len(server.calls)<before+2 and time.monotonic()<deadline:time.sleep(.01)
                    assert len(server.calls)==before+2 and not any(j.done() for j in jobs)
                    assert request(c,"/health").status==200
                    assert request(c,SUMMARY,AUTH)==json_response(503,{"detail":"dubbing status service busy"})
                    for job in jobs:assert job.result().body["gpu_loaded"] is True
                assert state()==snapshot
                # Genuine 3s fixed command deadline and fake process group
                # reap; Rust/C both report unknown on timeout.
                unit.write_text("timeout");before=len(server.calls)
                start_time=time.monotonic()
                pair=compare(ports,NATIVE,AUTH)
                assert pair[0]==pair[1] and pair[0].body["service_state"]=="unknown"
                assert 5.5<time.monotonic()-start_time<9 and len(server.calls)==before
                unit.write_text("huge")
                assert request(c,NATIVE,AUTH).body["service_state"]=="unknown"
                # Shutdown while fake systemctl is still blocked. Verify child
                # reaped; never signal an external PID in the test itself.
                unit.write_text("timeout");before=len(unit_pid.read_text().splitlines())
                peer=socket.create_connection(("127.0.0.1",c),timeout=2)
                try:
                    peer.sendall((f"GET {NATIVE} HTTP/1.1\r\nHost: 127.0.0.1:{c}\r\n"
                                  f"x-videoroll-v2-internal-token: {f.TOKEN}\r\nConnection: close\r\n\r\n").encode())
                    deadline=time.monotonic()+2
                    while len(unit_pid.read_text().splitlines())<=before and time.monotonic()<deadline:time.sleep(.01)
                    pids=unit_pid.read_text().splitlines()
                    assert len(pids)==before+1
                    child=int(pids[-1]);assert Path(f"/proc/{child}").exists()
                    mark=time.monotonic()
                    instances[1][0].terminate()
                    assert instances[1][0].wait(timeout=5)==0
                    assert time.monotonic()-mark<2.5 and not Path(f"/proc/{child}").exists()
                finally:peer.close()

                print("PASS Echo Rust/C DTO/config/revision/gate/count/health validation, fixed fake systemctl, timeout and async saturation",flush=True)
            finally:
                for i in reversed(instances):f.stop(i)
            # Invalid configured origin: both runtimes must not call any
            # server. No actual network origin other than local mock.
            unit.write_text("active")
            for origin in (env["VIDEOROLL_V2_INDEX_ECHO_URL"]+"/path",
                           env["VIDEOROLL_V2_INDEX_ECHO_URL"]+"?",
                           env["VIDEOROLL_V2_INDEX_ECHO_URL"].replace("127.0.0.1","127.0.0.2")):
                pair=[];before=len(server.calls)
                try:
                    for binary in (f.RUST,f.C):pair.append(start(binary,root,db,dict(env,VIDEOROLL_V2_INDEX_ECHO_URL=origin)))
                    paired([x[2] for x in pair],accepting_jobs=False,gpu_loaded=None)
                    assert len(server.calls)==before
                finally:
                    for instance in reversed(pair):f.stop(instance)
            print("PASS invalid Echo origin rejects before mock call, host systemctl untouched",flush=True)
    finally:
        server.shutdown();server.server_close();thread.join(2)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
