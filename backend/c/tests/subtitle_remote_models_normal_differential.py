#!/usr/bin/env python3
"""B85 actual normal C HTTPS and actual Rust/C test-policy HTTP.
Only private namespace-local synthetic aliases, CA, hosts, tokens and PG.
The private certificate is not a Rust native webpki root: never claim actual
Rust normal HTTPS successful TLS parity from this local qualification.
"""
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import socket
import stat
import struct
import ssl
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[2]
BORROWED={
 "subtitle_intel_hardware_differential.py":"eee5828cd5dea7ae0fa42b1adad749e245df951d05aee93e6439daf82f9eeac4",
 "canonical_import_presets_wire.py":"36c90a0a80b989d1a8de9026b6ad2bf06a7bbc49f98bfcb989ecd35fa77605f6",
 "subtitle_retranslate_completion_differential.py":"a0d0a377c6c22a84ecfb16fbd19fef236ab7f6ae4b50190082cdcf48925727ec",
 "subtitle_embedding_dir_error_differential.py":"e6422ea376a7d16af5d263214d5b582b09f0bfd62b02cce55a8d99351746e394",
}
RUST_REF="8c265a10d8cf5ad646abe5a055201677ab93a3a2"
def digest(p):
    with p.open("rb") as f:return hashlib.file_digest(f,"sha256").hexdigest()
def borrowed():
    assert __debug__ and all(digest(HERE/k)==v for k,v in BORROWED.items())
borrowed()
import subtitle_intel_hardware_differential as isolation
import subtitle_retranslate_completion_differential as base

def git(*args):return subprocess.check_output(["git","-C",str(ROOT),*args])
def fence():
    borrowed()
    assert digest(Path(__file__).resolve())==os.environ["VIDEOROLL_B85_WIRE_SHA256"]
    assert git("rev-parse","HEAD").decode().strip()==os.environ["VIDEOROLL_B85_HEAD"]
    assert hashlib.sha256(git("diff","--binary","HEAD")).hexdigest()==os.environ["VIDEOROLL_B85_DIRTY_SHA256"]
    assert not git("ls-files","--others","--exclude-standard")
    assert git("diff","--name-only",RUST_REF,"HEAD","--","rust/").decode().splitlines()==["rust/src/bilibili_batch_reconcile_v1.rs"]
    for p in ("rust/src/subtitle_remote_models_v1.rs","rust/src/subtitle_providers_v1.rs",
      "rust/src/providers.rs","rust/src/secret_compat.rs","rust/src/parity.rs","rust/src/api.rs",
      "rust/src/auth.rs","rust/src/browser_gateway_v1.rs","rust/src/error.rs","rust/Cargo.toml","rust/Cargo.lock"):
        assert git("hash-object",p)==git("rev-parse",RUST_REF+":"+p)

def id_tuple(path):
    s=path.lstat();return s.st_dev,s.st_ino,s.st_uid,s.st_gid,stat.S_IMODE(s.st_mode)
class PrivatePG(isolation.PrivatePG):
    LABEL="org.videoroll.fixture.b85"
    FINAL=(999,0,0o1775)
    def __init__(self,root,env):
        super().__init__(root,env);self.name="vr-b85-catalog-"+self.owner
        self.root_id=id_tuple(root);assert self.root_id[2:]==(0,0,0o700)
        self.socket_id=None;self.pg_socket_id=None
        self.ready=False
    snapshot=base.OwnedPG.snapshot
    def observe(self,ident):
        assert id_tuple(self.root)==self.root_id and self.socket_id is not None
        assert id_tuple(self.socket)[:2]==self.socket_id[:2]
        super().verify(ident)
        assert id_tuple(self.root)==self.root_id
        current=id_tuple(self.socket);assert current[:2]==self.socket_id[:2]
        return current
    def verify(self,ident):
        current=self.observe(ident)
        assert current[2:]==self.FINAL if self.ready else current[2:] in (self.socket_id[2:],self.FINAL)
        if self.pg_socket_id is not None:
            path=self.socket/".s.PGSQL.5432";assert stat.S_ISSOCK(path.lstat().st_mode)
            assert id_tuple(path)==self.pg_socket_id
    def docker(self,*args,**kwargs):
        # Every exec (including migrations and subsequent fixture SQL)
        # requires the exact finalized directory and owned container.
        if args and args[0]=="exec":
            # docker exec [-i] ID ...
            ident=args[2] if args[1]=="-i" else args[1]
            assert self.ready and ident==self.container;self.verify(ident)
        return super().docker(*args,**kwargs)
    def start(self):
        self.socket.mkdir(mode=0o777);self.socket.chmod(0o777)
        self.socket_id=id_tuple(self.socket)
        assert self.socket_id[2:]==(0,0,0o777) and self.listed() is None
        result=self.docker("create","--pull=never","--network","none","--name",self.name,
            "--label",self.LABEL+"="+self.owner,"-v",str(self.socket)+":/var/run/postgresql",
            "-e","POSTGRES_PASSWORD="+self.secret,self.IMAGE,stdout=subprocess.PIPE,text=True)
        ident=result.stdout.strip();assert re.fullmatch(r"[0-9a-f]{64}",ident)
        self.container=ident;self.verify(ident)
        self.docker("start",ident,stdout=subprocess.DEVNULL)
        deadline=time.monotonic()+8
        while time.monotonic()<deadline:
            # Intermediate owner/mode is observation only, never authority
            # for a readiness/SQL exec or migration.
            current=self.observe(ident)
            if current[2:]==self.FINAL:
                self.verify(ident);assert id_tuple(self.socket)==current
                self.ready=True;break
            time.sleep(.1)
        else:raise AssertionError("private PG exact final socket directory identity unavailable")
        for _ in range(120):
            self.verify(ident)
            check=subprocess.run(["docker","--host","unix:///var/run/docker.sock","exec",ident,
                "pg_isready","-h","127.0.0.1","-U","postgres"],env=self.env,
                stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=5)
            path=self.socket/".s.PGSQL.5432"
            if check.returncode==0 and path.exists() and stat.S_ISSOCK(path.lstat().st_mode):
                self.pg_socket_id=id_tuple(path);assert self.pg_socket_id[2]==999
                self.verify(ident);break
            time.sleep(.25)
        else:raise RuntimeError("private Unix PG not ready")
        for file in [ROOT/"rust/tests/bootstrap_legacy_for_integration.sql",
                     *sorted((ROOT/"rust/migrations").glob("*.sql"))]:
            with file.open("rb") as src:
                self.docker("exec","-i",ident,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1",
                            stdin=src,stdout=subprocess.DEVNULL)
        return "postgresql://postgres:"+self.secret+"@localhost/postgres?host="+quote(str(self.socket),safe="")

# These are public-classified address literals ONLY as private lo aliases.
# The private network namespace has no other interface, no default route
# or main-table route. No real public address can be contacted.
IP="1.1.1.1";ALT="1.0.0.1";HOST="catalog-b85.invalid"
EXCESS_IPS=tuple(f"1.2.3.{i}" for i in range(1,18))
MARKER="b85-synthetic-token"
P="/subtitle/translate/model-providers/"
def run(*argv):return subprocess.run(argv,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=15)
def identity(path):
    st=path.stat();rows=tuple(x for x in Path("/proc/self/mountinfo").read_text().splitlines() if x.split(" - ",1)[0].split()[4]==str(path))
    return st.st_dev,st.st_ino,rows
def bind_owned(source,target,mounts):
    before=identity(target);mounts.append((source,target,before))
    run("/usr/bin/mount","--bind",str(source),str(target))
    run("/usr/bin/mount","-o","remount,bind,ro",str(target))
    now=identity(target)
    assert target.samefile(source) and len(now[2])==len(before[2])+1 and set(before[2]).issubset(now[2])
    assert any("ro" in row.split()[5].split(",") for row in now[2] if row not in before[2])
def restore(mounts):
    for source,target,before in reversed(mounts):
        current=identity(target)
        if current!=before:
            assert target.samefile(source) and len(current[2])==len(before[2])+1 and set(before[2]).issubset(current[2])
            run("/usr/bin/umount",str(target))
        assert identity(target)==before
def make_certs(root):
    ca=root/"ca";ca.mkdir();key=root/"ca.key";cert=ca/"ca-certificates.crt"
    run("/usr/bin/openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1",
        "-subj","/CN=B85 Synthetic Root","-keyout",str(key),"-out",str(cert),
        "-addext","basicConstraints=critical,CA:TRUE","-addext","keyUsage=critical,keyCertSign,cRLSign")
    serverkey=root/"server.key";csr=root/"server.csr";servercert=root/"server.pem";ext=root/"extensions"
    ext.write_text("subjectAltName=DNS:"+HOST+",IP:"+IP+"\nbasicConstraints=CA:FALSE\nkeyUsage=digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n")
    run("/usr/bin/openssl","req","-newkey","rsa:2048","-nodes","-subj","/CN="+HOST,"-keyout",str(serverkey),"-out",str(csr))
    run("/usr/bin/openssl","x509","-req","-in",str(csr),"-CA",str(cert),"-CAkey",str(key),"-CAcreateserial",
        "-days","1","-extfile",str(ext),"-out",str(servercert))
    badkey=root/"bad.key";badcert=root/"bad.pem"
    run("/usr/bin/openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1","-subj","/CN="+HOST,
        "-addext","subjectAltName=DNS:"+HOST,"-keyout",str(badkey),"-out",str(badcert))
    # CApath contains only synthetic certificate. Do not read host roots.
    run("/usr/bin/openssl","rehash",str(ca))
    return ca,(servercert,serverkey),(badcert,badkey)
class Server:
    def __init__(self,addr,tls=None):
        self.hits=[];self.sni=[];self.hold=threading.Event();self.mode="good";self.data=b'{"data":[{"id":"z"},{"id":"a","context_length":1024,"max_output_tokens":128},{"id":"a","context_length":55}]}'
        self.redirect=None;outer=self
        class Handler(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_GET(self):
                outer.hits.append((self.path,self.headers.get("Authorization"),self.headers.get("Host")))
                mode=outer.mode;body=outer.data
                if mode=="redirect":
                    self.send_response(302);self.send_header("Location",outer.redirect);self.end_headers();return
                if mode=="http_error":self.send_response(401);self.end_headers();return
                if mode=="slow":time.sleep(17)
                if mode=="hold":outer.hold.wait(12)
                if mode=="bad_json":body=b"{broken"
                if mode=="wrong_format":body=b'{"not_data":[]}'
                if mode=="large":self.send_response(200);self.send_header("Content-Length","2097153");self.end_headers();return
                self.send_response(200)
                if mode!="large_stream":self.send_header("Content-Length",str(len(body)))
                self.end_headers()
                try:
                    if mode=="large_stream":self.wfile.write(b" "*2097153)
                    else:self.wfile.write(body)
                except (BrokenPipeError,ConnectionResetError,ssl.SSLError):pass
        class OwnedServer(ThreadingHTTPServer):
            daemon_threads=False;block_on_close=True
            def get_request(self):
                sock,peer=super().get_request();sock.settimeout(5)
                if tls:
                    try:sock=ctx.wrap_socket(sock,server_side=True)
                    except (OSError,ssl.SSLError):sock.close();raise
                return sock,peer
        if tls:
            ctx=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER);ctx.load_cert_chain(*tls)
            ctx.set_servername_callback(lambda _sock,name,_ctx:outer.sni.append(name))
        self.server=OwnedServer((addr,0),Handler)
        self.addr=addr;self.port=self.server.server_port
        self.thread=threading.Thread(target=self.server.serve_forever);self.thread.start()
    def close(self):
        self.hold.set();self.server.shutdown();self.server.server_close();self.thread.join(5);assert not self.thread.is_alive()

def call(instance,role,id,auth=True):
    headers=(isolation.API if role=="api" else isolation.HMAC) if auth else {}
    conn=http.client.HTTPConnection("127.0.0.1",instance[2],timeout=27)
    try:
        conn.request("GET",("/api/v1" if role=="api" else "")+P+id+"/remote-models",headers=headers)
        r=conn.getresponse();assert r.getheader("Location") is None and not 300<=r.status<400
        data=r.read(524289);assert len(data)<=524288
        mime=r.getheader("Content-Type")
        def unique(entries):
            result={}
            for k,v in entries:assert k not in result;result[k]=v
            return result
        return r.status,mime,json.loads(data,object_pairs_hook=unique) if mime and mime.startswith("application/json") else data.decode()
    finally:conn.close()

class OwnedDNS:
    """Bounded synthetic-only UDP responder, private lo:53. No recursion,
    forwarding, upstream or DNS answers. Drop precisely the slow query."""
    def __init__(self):
        self.hits=[];self.errors=[];self.stop=threading.Event()
        self.sock=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
        try:
            self.sock.bind(("127.0.0.1",53));self.sock.settimeout(.1)
            self.thread=threading.Thread(target=self.serve);self.thread.start()
        except BaseException:self.sock.close();raise
    def serve(self):
        try:
            while not self.stop.is_set():
                try:data,peer=self.sock.recvfrom(4097)
                except socket.timeout:continue
                assert peer[0]=="127.0.0.1" and 12<=len(data)<=4096
                ident,flags,qd,an,ns,ar=struct.unpack("!6H",data[:12])
                assert not (flags&0xF800) and qd==1 and an==ns==0 and ar<=1
                pos=12;labels=[]
                while True:
                    assert pos<len(data);n=data[pos];pos+=1
                    if not n:break
                    assert n<=63 and pos+n<=len(data) and len(labels)<64
                    labels.append(data[pos:pos+n].decode("ascii").lower());pos+=n
                assert pos+4<=len(data)
                qtype,qclass=struct.unpack("!2H",data[pos:pos+4]);pos+=4
                name=".".join(labels)
                assert qclass==1 and qtype in (1,28) and name in ("unmapped-b85.invalid","slow-b85.invalid"),name
                self.hits.append((name,qtype))
                if name=="slow-b85.invalid":continue
                # Echo one exact question, NXDOMAIN, no authority/additional.
                reply=struct.pack("!6H",ident,0x8003|(flags&0x0100),1,0,0,0)+data[12:pos]
                self.sock.sendto(reply,peer)
        except BaseException as e:self.errors.append(type(e).__name__)
    def close(self):
        self.stop.set();self.thread.join(3)
        assert not self.thread.is_alive();self.sock.close();assert not self.errors

def launch(binary,home,db,role,env):
    # Same exact B75 API/service command and isolated environment, adding
    # UDP syscall trace only for the synthetic DNS cancellation proof.
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    argv=[str(binary),"api"] if role=="api" else [str(binary),"service","subtitle-service"]
    trace=home/"trace"
    api_env=dict(env,HOME=str(home),DATABASE_URL=db,VIDEOROLL_V2_STORAGE_ROOT=str(home),
        VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=isolation.TOKEN,
        INTERNAL_API_SECRET=isolation.SECRET,VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
        VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
        VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false",
        VIDEOROLL_TEST_FORBIDDEN="synthetic-only")
    log=(home/"api.log").open("wb")
    try:
        process=subprocess.Popen(["strace","-ff","-qq","-s","4096","-e",
            "trace=execve,execveat,socket,connect,prctl,kill,wait4,waitid,setpgid,sendto,recvfrom,sendmsg,recvmsg,sendmmsg,recvmmsg",
            "-o",str(trace),*argv],env=api_env,stdout=log,stderr=log,start_new_session=True)
    except BaseException:log.close();raise
    return (process,log,port,trace,argv)

def raw_get(instance,role,id):
    sock=socket.create_connection(("127.0.0.1",instance[2]),timeout=3)
    try:
        headers=isolation.API if role=="api" else isolation.HMAC
        path=("/api/v1" if role=="api" else "")+P+id+"/remote-models"
        req="GET "+path+" HTTP/1.1\r\nHost: 127.0.0.1\r\n"+"".join(k+": "+v+"\r\n" for k,v in headers.items())+"Connection: close\r\n\r\n"
        sock.sendall(req.encode("ascii"));return sock
    except BaseException:sock.close();raise

def pressure(instance,role,tls):
    pending=[];tls.mode="hold";tls.hold.clear();first=len(tls.hits)
    try:
        for _ in range(2):pending.append(raw_get(instance,role,"plain"))
        deadline=time.monotonic()+5
        while len(tls.hits)<first+2 and time.monotonic()<deadline:time.sleep(.025)
        assert len(tls.hits)==first+2,"both normal HTTPS workers must be occupied"
        start=time.monotonic()
        assert call(instance,role,"plain")== (503,"application/json",{"detail":"workdir scanner busy"})
        assert time.monotonic()-start<2
        assert isolation.request(instance[2],"/health",{},2)[0]==200
        for sock in pending:sock.close()
        pending.clear();tls.mode="good"
        deadline=time.monotonic()+5
        while time.monotonic()<deadline:
            reply=call(instance,role,"plain")
            if reply[0]==200:break
            assert reply[0]==503,reply;time.sleep(.05)
        else:raise AssertionError("cancelled HTTPS workers did not release lane")
        # The held handlers cannot have supplied their response yet.
        assert not tls.hold.is_set() and len(tls.hits)==first+3
        assert isolation.request(instance[2],"/health",{},2)[0]==200
    finally:
        for sock in pending:sock.close()
        tls.mode="good";tls.hold.set()

def trace_records(instance):
    path=instance[3]
    return {int(f.name.rsplit(".",1)[1]):f.read_text().splitlines() for f in path.parent.glob(path.name+".*")}

def cancel_dns(instance,role,dns,tls):
    first=len(dns.hits);hits=len(tls.hits)
    client=raw_get(instance,role,"slow-dns")
    try:
        deadline=time.monotonic()+3
        while len(dns.hits)==first and time.monotonic()<deadline:time.sleep(.02)
        assert len(dns.hits)>first and all(x[0]=="slow-b85.invalid" for x in dns.hits[first:])
        records=trace_records(instance)
        children=[pid for pid,lines in records.items() if any('execve("/proc/self/exe", ["videoroll-c", "internal-catalog-resolve", "slow-b85.invalid"' in line for line in lines)]
        assert len(children)==1;child=children[0]
    finally:client.close()
    # Reap proof before the next request, not elapsed time alone. Only
    # existence checks; the fixture never signals resolver processes.
    deadline=time.monotonic()+4
    while time.monotonic()<deadline:
        lines=[line for rows in trace_records(instance).values() for line in rows]
        killed=any(line.startswith(f"kill({child}, SIGKILL)") and line.endswith("= 0") for line in lines)
        reaped=any(line.startswith(f"wait4({child},") and line.endswith(f"= {child}") for line in lines)
        if killed and reaped:
            try:os.kill(child,0)
            except ProcessLookupError:break
        time.sleep(.025)
    else:raise AssertionError("cancelled DNS resolver kill/reap not observed")
    assert len(tls.hits)==hits
    assert call(instance,role,"plain")[0]==200
    assert len(tls.hits)==hits+1 and isolation.request(instance[2],"/health",{},2)[0]==200

def trace(instance,pg,ports,resolver_hosts,normal):
    _,_,_,path,argv=instance;records=trace_records(instance);lines=[line for rows in records.values() for line in rows]
    initial="execve("+json.dumps(argv[0])+", ["+", ".join(json.dumps(x) for x in argv)+"], "
    initial_pids=[pid for pid,rows in records.items() if any(line.startswith(initial) and line.endswith("= 0") for line in rows)]
    assert len(initial_pids)==1;main_pid=initial_pids[0]
    resolver=set()
    for pid,rows in records.items():
        for line in rows:
            if not (line.startswith("execve(") or line.startswith("execveat(")):continue
            if line.startswith(initial) and line.endswith("= 0"):continue
            m=re.fullmatch(r'execve\("/proc/self/exe", \["videoroll-c", "internal-catalog-resolve", "([A-Za-z0-9.-]+)", "([0-9]+)", "([0-9]+)"\], .*\) = 0',line)
            assert normal and m and m[1] in resolver_hosts and int(m[2]) in ports and int(m[3])==main_pid, line
            assert pid not in resolver;resolver.add(pid)
    for pid,rows in records.items():
        if pid in resolver:
            assert any("prctl(PR_SET_PDEATHSIG, SIGKILL" in line and line.endswith("= 0") for line in rows)
            assert any(line.startswith(f"wait4({pid},") and line.endswith(f"= {pid}") for line in lines)
        # Source-selection probes from libc getaddrinfo are UDP connects
        # to exactly fixture-local addresses, never data sends. Track each
        # resolver FD independently; only its DNS or kernel netlink socket
        # may transmit or receive packets.
        fd_types={};fd_targets={}
        for line in rows:
            sock=re.match(r"socket\((AF_[A-Z0-9_]+), ([^,]+), .*\) = ([0-9]+)$",line)
            if pid in resolver and sock:
                fd=int(sock[3]);fd_types[fd]=(sock[1],sock[2]);fd_targets.pop(fd,None);continue
            op=re.match(r"(connect|sendto|recvfrom|sendmsg|recvmsg|sendmmsg|recvmmsg)\(([0-9]+),",line)
            if not op:continue
            action,fd=op[1],int(op[2])
            if "sa_family=AF_UNSPEC" in line:
                assert pid in resolver and action=="connect",line
                fd_targets.pop(fd,None);continue
            # Connected I/O carries no explicit address. Resolver data
            # must use its proven local DNS target or kernel netlink only.
            if "sa_family=" not in line:
                assert action!="connect",line
                if pid in resolver:assert fd_targets.get(fd)=="dns" or fd_types.get(fd,("",))[0]=="AF_NETLINK",line
                continue
            if 'sa_family=AF_UNIX, sun_path='+json.dumps(str(pg.socket/".s.PGSQL.5432")) in line:continue
            if 'sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"' in line and "ENOENT" in line:continue
            if "sa_family=AF_NETLINK" in line and "nl_pid=0" in line:continue
            matches=re.findall(r'sa_family=AF_INET, sin_port=htons\(([0-9]+)\), sin_addr=inet_addr\("([^"]+)"\)',line)
            assert matches and line.count("sa_family=")==len(matches),line
            for port,address in matches:
                if pid in resolver:
                    assert fd_types.get(fd,("",))[0]=="AF_INET" and "SOCK_DGRAM" in fd_types[fd][1],line
                    if address=="127.0.0.1" and int(port)==53:
                        if action=="connect":fd_targets[fd]="dns"
                        continue
                    # libc sources may probe UDP routing to candidates
                    # (including restricted mixed loopback); no send to
                    # a catalogue port is accepted from the resolver.
                    assert action=="connect" and address in ("127.0.0.1",IP,ALT,*EXCESS_IPS) and int(port) in ports,line
                    fd_targets[fd]="probe"
                else:
                    assert address in ("127.0.0.1",IP,ALT) and int(port) in ports,line
                    if not normal:assert address=="127.0.0.1",line
    if normal:assert resolver

def main():
    isolation.private_namespace();fence()
    rust=isolation.artifact("VIDEOROLL_RUST_TEST_BINARY","VIDEOROLL_B85_RUST_SHA256")
    normal=isolation.artifact("VIDEOROLL_C_TEST_BINARY","VIDEOROLL_B85_C_SHA256")
    mockc=isolation.artifact("VIDEOROLL_B85_LOOPBACK_BINARY","VIDEOROLL_B85_LOOPBACK_SHA256")
    root=Path(tempfile.mkdtemp(prefix="vr-b85-catalog-",dir="/tmp"));st=root.stat();owned=(st.st_dev,st.st_ino)
    print("Owned B85 root",root,flush=True)
    mounts=[];servers=[];instances=[];stopped=set();errors=[];success=False;aliases=[];ports=set();resolver_hosts=set();pg=None;dns=None;launch_pending=False
    env={"PATH":"/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C",
         "VIDEOROLL_V2_ALLOW_TEST_MODEL_CATALOG_LOOPBACK":"true"}
    try:
        pg=PrivatePG(root,env)
        ca,cert,badcert=make_certs(root)
        hosts=root/"hosts";hosts.write_text("127.0.0.1 localhost\n"+IP+" "+HOST+" wrong-b85.invalid mixed-b85.invalid\n"+
            ALT+" "+HOST+"\n127.0.0.1 mixed-b85.invalid\n"+"".join(f"1.2.3.{i} many-b85.invalid\n" for i in range(1,18)))
        nss=root/"nsswitch.conf";nss.write_text("hosts: files dns\npasswd: files\ngroup: files\n")
        bind_owned(hosts,Path("/etc/hosts"),mounts);bind_owned(nss,Path("/etc/nsswitch.conf"),mounts)
        resolv=root/"resolv.conf";resolv.write_text("nameserver 127.0.0.1\n")
        bind_owned(resolv,Path("/etc/resolv.conf"),mounts)
        bind_owned(ca,Path("/etc/ssl/certs"),mounts)
        nscd=Path("/run/nscd")
        if nscd.exists():
            empty=root/"nscd";empty.mkdir();bind_owned(empty,nscd,mounts)
        for ip in (IP,ALT,*EXCESS_IPS):
            run("/usr/sbin/ip","addr","add",ip+"/32","dev","lo");aliases.append(ip)
        isolation.private_namespace()
        addresses=json.loads(subprocess.check_output(["ip","-j","addr","show","dev","lo"],text=True))
        assert len(addresses)==1 and {x["local"] for x in addresses[0]["addr_info"] if x["family"]=="inet"}=={"127.0.0.1",IP,ALT,*EXCESS_IPS}
        launch_pending=True;dns=OwnedDNS();launch_pending=False
        launch_pending=True;http=Server("127.0.0.1");servers.append(http);launch_pending=False
        launch_pending=True;tls=Server(IP,cert);servers.append(tls);launch_pending=False
        launch_pending=True;bad=Server(IP,badcert);servers.append(bad);launch_pending=False
        http.redirect=f"http://127.0.0.1:{http.port}/forbidden";tls.redirect=http.redirect
        ports={s.port for s in servers}
        assert len(ports)==3
        encoded="dbplain:v1:"+MARKER
        def item(id,url,token=encoded):return {"id":id,"name":id,"base_url":url,"api_key_enc":token,"api_type":"openai","models":[]}
        saved=[item("http",f"http://127.0.0.1:{http.port}/api/v1"),
               item("http-no-key",f"http://127.0.0.1:{http.port}",""),
               item("plain",f"https://{HOST}:{tls.port}/root/v1"),
               item("literal",f"https://{IP}:{tls.port}/root"),
               item("wrong-host",f"https://wrong-b85.invalid:{tls.port}"),
               item("wrong-ca",f"https://{HOST}:{bad.port}"),
               item("mixed",f"https://mixed-b85.invalid:{tls.port}"),
               item("many",f"https://many-b85.invalid:{tls.port}"),
               item("missing-dns",f"https://unmapped-b85.invalid:{tls.port}"),
               item("slow-dns",f"https://slow-b85.invalid:{tls.port}"),
               item("private",f"https://127.0.0.1:{tls.port}"),
               item("bad-token",f"https://{HOST}:{tls.port}","dbplain:v1:bad\r\nkey"),
               item("credentials",f"https://user@{HOST}:{tls.port}"),
               item("query",f"https://{HOST}:{tls.port}?a=b")]
        db=pg.start();pg.verify(pg.container)
        base.write(pg,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',"+
          base.literal({"providers":saved})+",7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
        before=pg.snapshot()
        resolver_hosts={HOST,"wrong-b85.invalid","mixed-b85.invalid","many-b85.invalid","unmapped-b85.invalid","slow-b85.invalid"}
        exact=0;https_count=0
        expected=(200,"application/json",{"models":["a","z"],"details":{"a":{"context_window":1024,"max_output_tokens":128}}})
        for role in ("api","service"):
            group=[]
            for label,binary in (("rust",rust),("mock-c",mockc),("normal-c",normal)):
                home=root/(label+"-"+role);home.mkdir()
                launch_pending=True
                instance=launch(binary,home,db,role,env);item0=(instance,role,label);instances.append(item0);group.append(item0)
                launch_pending=False;isolation.ready(instance)
            a,b,c=group
            def get(x,id,auth=True):return call(x[0],role,id,auth)
            hit0=len(http.hits);assert get(a,"http")==get(b,"http")==expected
            assert http.hits[hit0:]==[("/api/v1/models","Bearer "+MARKER,f"127.0.0.1:{http.port}")]*2
            hit0=len(http.hits);assert get(a,"http-no-key")==get(b,"http-no-key")==expected
            assert http.hits[hit0:]==[("/v1/models",None,f"127.0.0.1:{http.port}")]*2
            hit0=len(http.hits);assert get(c,"http")[0]==400 and len(http.hits)==hit0
            exact+=2
            for mode,want in (("bad_json",502),("wrong_format",400),("http_error",502),("redirect",502),("large",400),("large_stream",400)):
                http.mode=mode;hit0=len(http.hits)
                left,right=get(a,"http"),get(b,"http")
                assert left==right and left[0]==want,(mode,left,right)
                assert len(http.hits)==hit0+2 and all(x[0]=="/api/v1/models" for x in http.hits[hit0:])
                exact+=1
            http.mode="good"
            for id in ("credentials","query","absent"):
                left,right,normal_reply=get(a,id),get(b,id),get(c,id)
                assert left==right==normal_reply and left[0]==400,(id,left,right,normal_reply)
                exact+=1
            # Rust test mode accepts HTTPS loopback as an exception;
            # C deliberately does not expand that permission. Compare
            # normal C with a separate flag-off Rust listener below.
            private_expected=get(c,"private")
            assert private_expected==get(b,"private") and private_expected[0]==400
            hit0=len(tls.hits);assert get(c,"plain")==expected
            assert tls.hits[hit0:]==[("/root/v1/models","Bearer "+MARKER,f"{HOST}:{tls.port}")]
            assert tls.sni[-1]==HOST;https_count+=1
            hit0=len(tls.hits);assert get(c,"literal")==expected
            assert tls.hits[hit0:]==[("/root/v1/models","Bearer "+MARKER,f"{IP}:{tls.port}")]
            https_count+=1
            for id,want in (("wrong-host",502),("wrong-ca",502),("mixed",400),("many",400),("missing-dns",502),("bad-token",400)):
                hit0=(len(tls.hits),len(bad.hits),len(http.hits));reply=get(c,id)
                assert reply[0]==want,(id,reply)
                assert hit0==(len(tls.hits),len(bad.hits),len(http.hits)),id
                https_count+=1
            for mode,want in (("bad_json",502),("wrong_format",400),("http_error",502),("redirect",502),("large",400),("large_stream",400),("slow",502)):
                tls.mode=mode;hit0=(len(tls.hits),len(http.hits));reply=get(c,"plain")
                assert reply[0]==want,(mode,reply)
                assert len(tls.hits)==hit0[0]+1 and len(http.hits)==hit0[1]
                https_count+=1
            tls.mode="good"
            pressure(c[0],role,tls);https_count+=1
            cancel_dns(c[0],role,dns,tls);https_count+=1
            hit0=(len(tls.hits),len(http.hits));assert get(c,"plain",False)[0]==401
            assert hit0==(len(tls.hits),len(http.hits));assert pg.snapshot()==before
            for item0 in reversed(group):
                inst,_,label=item0;stopped.add(inst[0])
                try:isolation.stop_owned(inst)
                except BaseException as e:errors.append("transition stop "+type(e).__name__);raise
                isolation.traced_children_absent(inst)
                trace(inst,pg,ports,resolver_hosts,label=="normal-c")
            # Real Rust normal policy must refuse HTTPS loopback before
            # dialing, without the original Rust test-only exception.
            home=root/("rust-normal-"+role);home.mkdir()
            normal_env=dict(env,VIDEOROLL_V2_ALLOW_TEST_MODEL_CATALOG_LOOPBACK="false")
            launch_pending=True;inst=launch(rust,home,db,role,normal_env)
            instances.append((inst,role,"rust-normal"));launch_pending=False;isolation.ready(inst)
            assert call(inst,role,"private")==private_expected;exact+=1
            stopped.add(inst[0])
            try:isolation.stop_owned(inst)
            except BaseException as e:errors.append("normal Rust stop "+type(e).__name__);raise
            isolation.traced_children_absent(inst);trace(inst,pg,ports,resolver_hosts,False)
        assert pg.snapshot()==before
        print(f"PASS {exact} actual Rust/C test-policy HTTP groups and {https_count} actual normal C HTTPS groups, full DB unchanged, no real provider or native Rust TLS trust claim",flush=True)
        success=True
    finally:
        if launch_pending:errors.append("uncertain listener/responder launch")
        for inst,role,label in reversed(instances):
            if inst[0] not in stopped:
                stopped.add(inst[0])
                try:isolation.stop_owned(inst)
                except BaseException as e:errors.append("stop "+type(e).__name__)
            try:isolation.traced_children_absent(inst)
            except BaseException as e:errors.append("absence "+type(e).__name__)
            try:trace(inst,pg,ports,resolver_hosts,label=="normal-c")
            except BaseException as e:errors.append("trace "+type(e).__name__)
        if dns is not None:
            try:dns.close()
            except BaseException as e:errors.append("DNS "+type(e).__name__)
        for server in reversed(servers):
            try:server.close()
            except BaseException as e:errors.append("server "+type(e).__name__)
        if pg is not None:
            try:pg.close()
            except BaseException as e:errors.append("PG "+type(e).__name__)
        # Never expose real host trust/DNS in a namespace that may still
        # contain a surviving traced process. Keep evidence/mounts on doubt.
        if not errors:
            try:
                for ip in reversed(aliases):run("/usr/sbin/ip","addr","del",ip+"/32","dev","lo")
                restore(mounts);isolation.private_namespace()
                restored=json.loads(subprocess.check_output(["ip","-j","addr","show","dev","lo"],text=True))
                assert len(restored)==1 and {x["local"] for x in restored[0]["addr_info"] if x["family"]=="inet"}=={"127.0.0.1"}
            except BaseException as e:errors.append("restore "+type(e).__name__)
        try:
            fence()
            for p,k in ((rust,"RUST"),(normal,"C"),(mockc,"LOOPBACK")):assert digest(p)==os.environ["VIDEOROLL_B85_"+k+"_SHA256"]
        except BaseException as e:errors.append("post fence "+type(e).__name__)
        if success and not errors:
            st=root.lstat();assert (st.st_dev,st.st_ino)==owned and root.parent==Path("/tmp") and root.name.startswith("vr-b85-catalog-")
            shutil.rmtree(root);assert not root.exists()
            print("PASS owned C/Rust process/PG/alias/mount/temp cleanup",flush=True)
        else:print("HOLD B85 evidence root",root,errors,flush=True)
        assert not errors
if __name__=="__main__":main()
