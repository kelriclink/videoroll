#!/usr/bin/env python3
"""Non-production conservative raw-path Caddy experiment.

Requires a separately verified Caddy binary (VIDEOROLL_CADDY_TEST_BINARY),
curl with HTTP/2, unshare/ip/socat and the existing disposable PG fixture.
No install, production config, public listener, container image pull or
host interface changes. All TCP backend/database bridge sockets are
isolated or bound to local disposable addresses. This is *not* a final
gateway policy: encoded non-UUID dynamic path values need call-site audit.
"""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote, urlsplit
from uuid import uuid4

import source_recovery_differential as fixture


def raw_path_pattern():
    # Deliberately conservative: allow ordinary ASCII route segments and
    # percent escapes only inside a complete legal UUID lexical segment.
    # Static route names cannot be percent-decoded into different handlers.
    # Escaped braces, URI colon, hex digits/hyphens and URN prefix are allowed.
    hexchar=r"(?:[0-9a-fA-F]|%(?:3[0-9]|4[1-6]|6[1-6]))"
    dash=r"(?:-|%2[dD])"
    canonical=dash.join(hexchar*n for n in (8,4,4,4,12))
    simple=hexchar*32
    def urletter(c):
        codes=(f"{ord(c.lower()):02x}",f"{ord(c.upper()):02x}")
        parts=["".join(f"[{x.lower()}{x.upper()}]" if x.isalpha() else x for x in code) for code in codes]
        return "(?:["+c.lower()+c.upper()+"]|%(?:"+"|".join(parts)+"))"
    colon=r"(?:[:]|%3[aA])"
    urn="".join(urletter(c) for c in "urn")+colon+"".join(urletter(c) for c in "uuid")+colon+canonical
    braced=r"(?:\x7b|%7[bB])"+canonical+r"(?:\x7d|%7[dD])"
    segment="(?:[A-Za-z0-9._~:@-]+|"+canonical+"|"+simple+"|"+urn+"|"+braced+")"
    return "^/(?:"+segment+"(?:/"+segment+")*)?(?:\\?.*)?$"


def caddyfile(socket_path, upstream_port):
    # orig_uri (raw RequestURI), NOT orig_uri.path (already decoded).
    # Forbid dot-only raw path segments separately. Repeated slashes and
    # percent encoded non-UUID structural bytes cannot satisfy allowlist.
    policy="!{http.request.orig_uri}.matches(r'"+raw_path_pattern()+"') || {http.request.orig_uri}.matches(r'^[^?]*/\\.+(?:/|\\?|$)')"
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


def stop_group(process):
    if process is None:
        return
    try:
        os.killpg(process.pid,signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid,signal.SIGKILL)
        process.wait(timeout=5)


def wait_until(predicate, processes, timeout=12):
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        if predicate():
            return
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(f"fixture subprocess exited {process.returncode}")
        time.sleep(.1)
    raise RuntimeError("fixture startup timed out")


def child():
    # Child's loopback is *not* the host's TCP loopback. The only exposed
    # frontend is a mode-0700-parent-directory Unix socket, accessible by
    # the parent test process. DB is bridged by another private Unix socket.
    subprocess.run(["ip","link","set","lo","up"],check=True)
    root=Path(os.environ["VR_CADDY_EXPERIMENT_ROOT"])
    binary=Path(os.environ["VIDEOROLL_CADDY_TEST_BINARY"])
    port=int(os.environ["VR_CADDY_EXPERIMENT_PORT"])
    backend_log=(root/"backend.log").open("wb")
    caddy_log=(root/"caddy.log").open("wb")
    backend=subprocess.Popen([str(fixture.C),"api"],env=os.environ,
                             stdout=backend_log,stderr=subprocess.STDOUT)
    proxy=None
    try:
        def healthy():
            return subprocess.run(["curl","--noproxy","*","-fsS","--max-time","1",
                f"http://127.0.0.1:{port}/health"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0
        wait_until(healthy,[backend])
        proxy=subprocess.Popen([str(binary),"run","--config",str(root/"Caddyfile"),"--adapter","caddyfile"],
                                env=os.environ,stdout=caddy_log,stderr=subprocess.STDOUT)
        wait_until(lambda:(root/"gate.sock").is_socket(),[backend,proxy])
        (root/"ready").write_text(os.readlink("/proc/self/ns/net"))
        while backend.poll() is None and proxy.poll() is None:
            time.sleep(.3)
        raise RuntimeError("isolated backend/gateway stopped unexpectedly")
    finally:
        for process in (proxy,backend):
            if process is not None and process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
        backend_log.close()
        caddy_log.close()


def query(sock, protocol, path, method="GET", *, auth=True):
    cmd=["curl","--noproxy","*","--silent","--show-error","--max-time","8","--globoff","--path-as-is",
         "--unix-socket",str(sock),"--http2-prior-knowledge" if protocol=="2" else "--http1.1",
         "--request",method,"--write-out","\n%{http_code} %{http_version}"]
    if auth:
        cmd += ["--header","x-videoroll-v2-internal-token: "+fixture.TOKEN]
    cmd += ["http://localhost"+path]
    raw=subprocess.check_output(cmd,text=True)
    body,status=raw.rsplit("\n",1)
    code,http_version=status.split()
    assert http_version==("2" if protocol=="2" else "1.1"),(path,status)
    return int(code),body


def assert_gateway(root,task):
    sock=root/"gate.sock"
    base=f"/api/v1/tasks/{task}"
    for proto in ("1.1","2"):
        for path in (
            base+"%2Factions%2Fstop",base+"/actions%2Fstop",base+"/actions/stop/../stop",
            base+"/actions/./stop",base+"/actions/%2E/stop",base+"/actions/%2e%2e/actions/stop",
            base+"/actions//stop",base+"/actions/%73top",base+"/actions/stop%3Fjunk",
            base+"/actions/stop%00junk",base+"/actions/stop%23junk",base+"/actions/stop%5Cjunk",
            base+"/actions/stop;extra",base+"/actions/stop+extra",base+"/actions/stop&extra",
            "/api/v1/tasks/actions/stop_all%3Fjunk"):
            before=fixture.sql(f"SELECT to_jsonb(t)::text FROM tasks t WHERE id='{task}'")
            code,body=query(sock,proto,path,"POST")
            assert code==400,(proto,path,code,body)
            assert fixture.sql(f"SELECT to_jsonb(t)::text FROM tasks t WHERE id='{task}'")==before,(proto,path)
        # Query data after the genuine '?' may contain encoded delimiters and
        # dot sequences without being mistaken for path bytes.
        for form in (task,task.upper(),task.replace("-",""),"%7B"+task+"%7D",
                     "URN%3AUUID%3A"+task.upper(),
                     "".join(f"%{ord(c):02X}" for c in task),
                     "".join(f"%{ord(c):02x}" for c in "urn:uuid:"+task)):
            code,body=query(sock,proto,"/api/v1/tasks/"+form+"/actions/stop?ignored=%2F..%2F%3F&other=1","POST")
            assert code==200,(proto,form,code,body)
            assert fixture.sql(f"SELECT status::text FROM tasks WHERE id='{task}'")=="canceled"
            assert query(sock,proto,base+"/actions/resume?ignored=%252F","POST")[0]==200
            assert fixture.sql(f"SELECT status::text FROM tasks WHERE id='{task}'")=="downloaded"
        assert query(sock,proto,base+"/actions/stop?ignored=1","POST",auth=False)[0]==401
        assert query(sock,proto,"/api/v1/tasks?limit=1")[0]==200
        code,body=query(sock,proto,base+"/publish_batches?limit=0")
        assert code==400 and json.loads(body)=={"detail":"invalid input: limit must be between 1 and 100"}
        for path in ("/health","/render-workers/v1/protocol","/api/render-workers/v1/protocol",
                     "/api/v1/auth/status","/api/v1/settings/review"):
            assert query(sock,proto,path+"?probe=%2F..%2F")[0]==200
        assert query(sock,proto,"/api/v1/settings%2Freview")[0]==400
        print(f"PASS Caddy HTTP/{proto} raw-path gate: 16 malformed mutations did not change fixture; accepted 7 UUID forms/true query/auth and worker/public GETs",flush=True)


def main():
    if len(sys.argv)==2 and sys.argv[1]=="--namespace-child":
        child()
        return
    caddy=Path(os.environ["VIDEOROLL_CADDY_TEST_BINARY"]).resolve()
    if not caddy.is_file():
        raise RuntimeError("supply a separately verified Caddy binary")
    print("Caddy version",subprocess.check_output([str(caddy),"version"],text=True).strip())
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-caddy-ingress-") as directory:
            root=Path(directory)
            # Obtain a host-free port to demonstrate that the child namespace
            # binds only its own loopback, not a host/public listener.
            with socket.socket() as free:
                free.bind(("127.0.0.1",0))
                upstream=free.getsockname()[1]
            pg=root/"pg"
            pg.mkdir()
            pg_socket=pg/".s.PGSQL.5432"
            host_db=urlsplit(db)
            bridge=subprocess.Popen(["socat",f"UNIX-LISTEN:{pg_socket},fork,mode=0600",
                         f"TCP4:127.0.0.1:{host_db.port}"],start_new_session=True,
                         stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            group=None
            try:
                wait_until(pg_socket.is_socket,[bridge])
                task=str(uuid4())
                fixture.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','downloaded','python')")
                # Connection credentials are fixture-only. Unix socket forwarding
                # bridges disposable PostgreSQL without sharing host TCP network.
                private_db=f"postgresql://postgres:{fixture.PASSWORD}@/postgres?host={quote(str(pg),safe='')}"
                env=dict(fixture.env_for(root,private_db),
                         VIDEOROLL_V2_BIND=f"127.0.0.1:{upstream}",
                         VIDEOROLL_RUST_TEST_BINARY=str(fixture.RUST),
                         VIDEOROLL_C_TEST_BINARY=str(fixture.C),
                         VIDEOROLL_CADDY_TEST_BINARY=str(caddy),
                         VR_CADDY_EXPERIMENT_ROOT=str(root),VR_CADDY_EXPERIMENT_PORT=str(upstream),
                         XDG_CONFIG_HOME=str(root/"config"),XDG_DATA_HOME=str(root/"data"))
                (root/"Caddyfile").write_text(caddyfile(root/"gate.sock",upstream))
                subprocess.run([str(caddy),"adapt","--config",str(root/"Caddyfile"),"--adapter","caddyfile","--validate"],
                               env=env,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
                child_log=(root/"namespace.log").open("wb")
                group=subprocess.Popen(["unshare","--net","--fork","--kill-child",sys.executable,
                                        str(Path(__file__).resolve()),"--namespace-child"],
                                       env=env,start_new_session=True,stdout=child_log,stderr=subprocess.STDOUT)
                try:
                    wait_until(lambda:(root/"ready").is_file(),[group])
                except Exception:
                    # Only isolated logs from synthetic configuration.
                    for name in ("namespace.log","backend.log","caddy.log"):
                        file=root/name
                        if file.is_file():
                            print(name,file.read_text(errors="replace")[-1500:])
                    raise
                assert (root/"ready").read_text()!=os.readlink("/proc/self/ns/net")
                try:
                    direct=socket.create_connection(("127.0.0.1",upstream),timeout=1)
                    direct.close()
                    raise AssertionError("host can bypass isolated backend binding")
                except ConnectionRefusedError:
                    pass
                print("PASS backend TCP loopback unreachable from host; distinct net namespace; only private gateway Unix socket exposed",flush=True)
                assert_gateway(root,task)
                child_log.close()
            finally:
                stop_group(group)
                stop_group(bridge)
    finally:
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
