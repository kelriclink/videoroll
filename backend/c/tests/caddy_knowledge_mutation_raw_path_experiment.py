#!/usr/bin/env python3
"""Private targeted raw-path mutation gate qualification, not deployment config.

Actual Rust and existing C dictionary no-key writes use generated PG only.
Raw HTTP/1.1 direct requests demonstrate unresolved LWS aliases; Caddy
guards API and HMAC upstreams before URI normalization in H1 and H2C.
The C knowledge generic route remains held. All upstreams live in a
distinct network namespace with only private gateway/PG Unix sockets.
Requires separately verified Caddy binary; no install/production config.
"""
import json
import os
import pathlib
import socket
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote,urlsplit

import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
import dictionary_promote_transaction_differential as t
import caddy_raw_path_ingress_experiment as gate

PROMOTE="/subtitle/dictionaries/promote"
KNOWLEDGE="/subtitle/knowledge/items"
def aliases(prefix,path):
    before,name=path.rsplit("/",1)
    return [prefix+x for x in (
        before+"%2F"+name,before+"%2f"+name,
        before+"/./"+name,before+"/%2E/"+name,
        before+"/x/../"+name,before+"/x/%2e%2e/"+name,
        before+"//"+name,before+"/%"+format(ord(name[0]),"02x")+name[1:],
        before+"/"+name+"%3Fjunk",before+"/"+name+"%00junk",
        before+"/"+name+"%23junk",before+"/"+name+"%5Cjunk",
        before+"/"+name+";extra",before+"/"+name+"%252Fjunk",
    )]
def caddyfile(root,ports):
    pattern=gate.raw_path_pattern()
    expression="!{http.request.orig_uri}.matches(r'"+pattern+"') || {http.request.orig_uri}.matches(r'^[^?]*/\\.+(?:/|\\?|$)')"
    header="{\n admin off\n auto_https off\n servers {\n protocols h1 h2c\n }\n}\n"
    for role,port,site in (("api",ports[2],12345),("hmac",ports[3],12346)):
        header+=f"""http://localhost:{site} {{
 bind unix/{root/('gate-'+role+'.sock')}
 route {{
   @bad expression `{expression}`
   respond @bad "invalid raw path" 400
   reverse_proxy 127.0.0.1:{port}
 }}
}}
"""
    return header

def child():
    subprocess.run(["ip","link","set","lo","up"],check=True)
    root=pathlib.Path(os.environ["VR_RAW_MUTATION_ROOT"])
    ports=json.loads(os.environ["VR_RAW_MUTATION_PORTS"])
    instances=[];proxy=None
    try:
        for label,binary,service,port in (
            ("rust-api",fixture.RUST,False,ports[0]),
            ("rust-hmac",fixture.RUST,True,ports[1]),
            ("c-api",fixture.C,False,ports[2]),
            ("c-hmac",fixture.C,True,ports[3])):
            log=(root/(label+".log")).open("wb")
            argv=[str(binary),"service","subtitle-service"] if service else [str(binary),"api"]
            env=dict(os.environ,VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
            proc=subprocess.Popen(argv,env=env,stdout=log,stderr=subprocess.STDOUT)
            instances.append((proc,log,port))
            gate.wait_until(lambda:subprocess.run(["curl","--noproxy","*","-fsS","--max-time","1",
                f"http://127.0.0.1:{port}/health"],stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL).returncode==0,[proc])
        log=(root/"caddy.log").open("wb")
        proxy=subprocess.Popen([os.environ["VIDEOROLL_CADDY_TEST_BINARY"],"run","--config",str(root/"Caddyfile"),
            "--adapter","caddyfile"],env=os.environ,stdout=log,stderr=subprocess.STDOUT)
        instances.append((proxy,log,0))
        gate.wait_until(lambda:all((root/("gate-"+r+".sock")).is_socket() for r in ("api","hmac")),[proxy])
        (root/"ready").write_text(json.dumps([os.getpid(),os.readlink("/proc/self/ns/net")]))
        while all(p.poll() is None for p,_,_ in instances):time.sleep(.25)
        raise RuntimeError("private backend/gateway stopped")
    finally:
        for instance in reversed(instances):fixture.stop(instance)

def request(path,body,headers,*,port=None,root=None,role=None,protocol="1.1",pid=None):
    if port is not None:
        # nsenter only the verified test child; no host listener route.
        cmd=["nsenter","--target",str(pid),"--net","--","curl"]
        endpoint=f"http://127.0.0.1:{port}"
    else:
        cmd=["curl","--unix-socket",str(root/("gate-"+role+".sock"))]
        endpoint="http://localhost:"+("12345" if role=="api" else "12346")
    cmd+=["--noproxy","*","--silent","--show-error","--max-time","8","--globoff","--path-as-is",
          "--http2-prior-knowledge" if protocol=="2" else "--http1.1",
          "--request","POST","--header","Content-Type: application/json","--data-binary",json.dumps(body),
          "--write-out","\n%{http_code} %{http_version}"]
    for k,v in headers.items():cmd+=["--header",f"{k}: {v}"]
    result=subprocess.run(cmd+[endpoint+path],capture_output=True,text=True)
    # LWS may close malformed paths before response. Only direct diagnostic
    # calls may count a failed connection as a rejection; gated must answer.
    chunks=result.stdout.rsplit("\n",1)
    assert len(chunks)==2,(path,result.returncode,result.stderr)
    code,version=chunks[1].split()
    if result.returncode==0:assert version==protocol,(path,version,protocol)
    else:
        assert port is not None,(path,result.returncode,result.stderr)
        print("DIRECT-TRANSPORT",path,code,"curl",result.returncode,flush=True)
        return 0,chunks[0]
    return int(code),chunks[0]

def check(root,ports,pid):
    for role,prefix,rust_port,c_port,h in (
            ("api","/api/v1",ports[0],ports[2],read.API),
            ("hmac","",ports[1],ports[3],read.HEADER)):
        body={"entry_id":t.E1,"status":"approved","confidence":.85}
        kbody={"term":"fixture generic","translation":"test"}
        def direct(port,path,payload,headers=h):
            return request(path,payload,headers,port=port,pid=pid)
        def guarded(proto,path,payload,headers=h):
            return request(path,payload,headers,root=root,role=role,protocol=proto)
        # Valid canonical write control vs actual original SQL row.
        t.seed();a=direct(rust_port,prefix+PROMOTE,body);assert a[0]==200,a
        want=t.normalized(t.state()["knowledge"])
        t.seed();b=direct(c_port,prefix+PROMOTE,body);assert b[0]==200,b
        assert want==t.normalized(t.state()["knowledge"])
        vulnerable=0;rejected=0;rust_accepted=0
        for path in aliases(prefix,PROMOTE):
            t.seed();before=t.state();a=direct(rust_port,path,body)
            if a[0]==200:rust_accepted+=1
            else:
                rejected+=1;assert t.state()==before,(role,path,a)
            t.seed();before=t.state();b=direct(c_port,path,body)
            if a[0]!=200 and t.state()!=before:
                assert b[0]==200,(role,path,b);vulnerable+=1
                print("EXPECTED-BLOCKER direct",role,path,"Rust",a[0],"C",b[0],flush=True)
            # The next loop always starts from a clean synthetic row set.
        assert rejected and vulnerable,(role,rejected,vulnerable)
        print("DIRECT",role,"Rust rejected",rejected,"C aliases mutating",vulnerable,
              "Rust accepted",rust_accepted,flush=True)
        for proto in ("1.1","2"):
            for path in aliases(prefix,PROMOTE):
                t.seed();before=t.state()
                code,bodytext=guarded(proto,path,body)
                assert code==400 and before==t.state(),(role,proto,path,code,bodytext)
            for path in aliases(prefix,KNOWLEDGE):
                t.seed();before=t.state()
                code,bodytext=guarded(proto,path,kbody)
                assert code==400 and before==t.state(),(role,proto,path,code,bodytext)
            # Canonical generic is still a 501 before write; ensure no
            # path qualification accidentally exposes the dormant handler.
            t.seed();before=t.state()
            code,data=guarded(proto,prefix+KNOWLEDGE,kbody)
            assert code==501 and before==t.state(),(role,proto,code,data)
            code,data=guarded(proto,prefix+PROMOTE+"?probe=%2F..%2F%3F",body,{})
            assert code==401 and before==t.state(),(role,proto,code,data)
            wrong={k:"wrong" for k in h}
            code,data=guarded(proto,prefix+PROMOTE,body,wrong)
            assert code in (401,403) and before==t.state(),(role,proto,code,data)
            code,data=guarded(proto,prefix+PROMOTE+"?probe=%2F..%2F%3F",body)
            assert code==200,(role,proto,code,data)
            assert want==t.normalized(t.state()["knowledge"])
            print("PASS",role,"HTTP/"+proto, "28 alias rejects no-write, canonical query/control exact, auth and generic hold",flush=True)

def main():
    if sys.argv[1:]==["--namespace-child"]:child();return
    caddy=pathlib.Path(os.environ["VIDEOROLL_CADDY_TEST_BINARY"]).resolve()
    assert caddy.is_file()
    print("Caddy",subprocess.check_output([str(caddy),"version"],text=True).strip())
    group=bridge=None
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-caddy-mutation-") as directory:
            root=pathlib.Path(directory);ports=[]
            sockets=[socket.socket() for _ in range(4)]
            try:
                for s in sockets:s.bind(("127.0.0.1",0));ports.append(s.getsockname()[1])
            finally:
                for s in sockets:s.close()
            pg=root/"pg";pg.mkdir();pg_socket=pg/".s.PGSQL.5432"
            bridge=subprocess.Popen(["socat",f"UNIX-LISTEN:{pg_socket},fork,mode=0600",
                f"TCP4:127.0.0.1:{urlsplit(db).port}"],start_new_session=True,
                stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            try:
                gate.wait_until(pg_socket.is_socket,[bridge])
                private_db=f"postgresql://postgres:{fixture.PASSWORD}@localhost/postgres?host={quote(str(pg),safe='')}&sslmode=disable"
                write.gate="true"
                env=dict(fixture.env_for(root,private_db),
                    VIDEOROLL_RUST_TEST_BINARY=str(fixture.RUST),VIDEOROLL_C_TEST_BINARY=str(fixture.C),
                    VIDEOROLL_CADDY_TEST_BINARY=str(caddy),INTERNAL_API_SECRET=read.SECRET,
                    VR_RAW_MUTATION_ROOT=str(root),VR_RAW_MUTATION_PORTS=json.dumps(ports),
                    XDG_CONFIG_HOME=str(root/"config"),XDG_DATA_HOME=str(root/"data"))
                (root/"Caddyfile").write_text(caddyfile(root,ports))
                subprocess.run([str(caddy),"adapt","--config",str(root/"Caddyfile"),"--adapter","caddyfile","--validate"],
                    env=env,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
                with (root/"namespace.log").open("wb") as log:
                    group=subprocess.Popen(["unshare","--net","--fork","--kill-child",sys.executable,
                        str(pathlib.Path(__file__).resolve()),"--namespace-child"],env=env,
                        start_new_session=True,stdout=log,stderr=subprocess.STDOUT)
                    try:
                        gate.wait_until(lambda:(root/"ready").is_file(),[group],timeout=30)
                        pid,ns=json.loads((root/"ready").read_text())
                        assert os.readlink(f"/proc/{pid}/ns/net")==ns!=os.readlink("/proc/self/ns/net")
                        # Parent can reach only private gate/PG sockets, not
                        # a direct upstream listener on its TCP network.
                        for port in ports:
                            try:
                                with socket.create_connection(("127.0.0.1",port),timeout=1):pass
                            except ConnectionRefusedError:continue
                            raise AssertionError("host can reach upstream port")
                        print("PASS four backend listeners unreachable from host; private namespace verified",flush=True)
                        check(root,ports,pid)
                    except BaseException:
                        for f in root.glob("*.log"):
                            print(f.name,f.read_text(errors="replace")[-1200:],flush=True)
                        raise
                    finally:gate.stop_group(group);group=None
            finally:gate.stop_group(bridge);bridge=None
    finally:
        gate.stop_group(group);gate.stop_group(bridge)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
