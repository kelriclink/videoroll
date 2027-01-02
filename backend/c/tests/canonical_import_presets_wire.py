#!/usr/bin/env python3
"""Canonical GET import-presets only: genuine isolated original Rust/C HTTP.
No actual settings/data, credentials, provider calls, redirects, or HTTP writes.
Run in a new private loopback-only netns with exact matching binaries.
"""
import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.parse import quote

ROOT=Path(__file__).resolve().parents[3]
PATH="/api/v1/subtitle/dictionaries/import-presets"
EXPECTED=[{
    "key":"ecdict","label":"ECDICT","name":"ECDICT","slug":"ecdict",
    "description":"Free English to Chinese dictionary database.",
    "source_lang":"en","target_lang":"zh","format_name":"ecdict","license":"MIT",
    "license_url":"https://github.com/skywind3000/ECDICT/blob/master/LICENSE",
    "source_url":"https://github.com/skywind3000/ECDICT","version":"","domain":"",
    "priority":80,"recommended_full_import":True,"recommended_max_entries":0,
}]
DENIED=(401,"application/json",{"detail":"not authorized"})


def command(args,env,**kwargs):
    return subprocess.run(args,env=env,check=True,timeout=120,**kwargs)


def output(args,env):
    return command(args,env,stdout=subprocess.PIPE,text=True).stdout.strip()


def namespace(env):
    assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    links=json.loads(output(["ip","-j","link","show"],env))
    assert len(links)==1 and links[0]["ifname"]=="lo" and "UP" in links[0]["flags"]
    for family in ("-4","-6"):
        assert not json.loads(output(["ip",family,"-j","route","show"],env))


class PrivatePG:
    def __init__(self,root,env):
        self.root=root
        self.env=env
        self.container=None
        self.socket=root/"pg"
        self.secret=secrets.token_hex(16)

    def docker(self,*args,**kw):
        return command(["docker","--host","unix:///var/run/docker.sock",*args],self.env,**kw)

    def start(self):
        self.socket.mkdir(mode=0o777)
        self.socket.chmod(0o777)
        name="vr-b62-presets-"+secrets.token_hex(12)
        result=self.docker("create","--pull=never","--network","none","--name",name,
            "-v",str(self.socket)+":/var/run/postgresql",
            "-e","POSTGRES_PASSWORD="+self.secret,"pgvector/pgvector:pg18",
            stdout=subprocess.PIPE,text=True)
        ident=result.stdout.strip()
        assert re.fullmatch(r"[0-9a-f]{64}",ident)
        self.container=ident
        self.docker("start",ident,stdout=subprocess.DEVNULL)
        info=json.loads(self.docker("inspect",ident,stdout=subprocess.PIPE,text=True).stdout)[0]
        assert info["Id"]==ident and info["HostConfig"]["NetworkMode"]=="none"
        assert not info["HostConfig"]["PortBindings"]
        for _ in range(120):
            ready=subprocess.run(["docker","--host","unix:///var/run/docker.sock","exec",ident,
                "pg_isready","-h","127.0.0.1","-U","postgres"],env=self.env,
                stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=5)
            if ready.returncode==0 and (self.socket/".s.PGSQL.5432").is_socket():
                break
            time.sleep(.25)
        else:
            raise RuntimeError("private PG startup unavailable")
        for file in [ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",
                     *sorted((ROOT/"migrations/sql").glob("*.sql"))]:
            with file.open("rb") as src:
                self.docker("exec","-i",ident,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1",
                            stdin=src,stdout=subprocess.DEVNULL)
        return "postgresql://postgres:"+self.secret+"@localhost/postgres?host="+quote(str(self.socket),safe="")

    def sql(self,query):
        return self.docker("exec",self.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                           "-c","BEGIN READ ONLY; "+query+"; COMMIT;",stdout=subprocess.PIPE,text=True).stdout.strip()

    def snapshot(self):
        # Fingerprint all private public-schema ordinary tables. Read-only,
        # sorted text rows, no dumps/contents emitted, no real data.
        tables=json.loads(self.sql("SELECT coalesce(json_agg(tablename ORDER BY tablename),'[]') FROM pg_tables WHERE schemaname='public'"))
        digests=[]
        for table in tables:
            ident='"'+table.replace('"','""')+'"'
            digests.append([table,self.sql("SELECT count(*)::text || ':' || md5(coalesce(string_agg(to_jsonb(t)::text, E'\\n' ORDER BY to_jsonb(t)::text),'')) FROM public."+ident+" t")])
        return hashlib.sha256(json.dumps(digests,separators=(",",":")).encode()).hexdigest()

    def close(self):
        if self.container:
            self.docker("rm","-f","-v",self.container,stdout=subprocess.DEVNULL)
            self.container=None


def typed(value):
    # bool/int must not compare equal; preserve all JSON node types.
    if isinstance(value,dict):
        return ("object",tuple(sorted((k,typed(v)) for k,v in value.items())))
    if isinstance(value,list):
        return ("array",tuple(typed(x) for x in value))
    return (type(value).__name__,value)


def request(port,path,token=None):
    assert path in ("/health",PATH,PATH+"?fixture=marker")
    conn=http.client.HTTPConnection("127.0.0.1",port=port,timeout=5)
    try:
        headers={} if token is None else {"x-videoroll-v2-internal-token":token}
        conn.request("GET",path,headers=headers)
        rsp=conn.getresponse()
        mime=rsp.getheader("Content-Type")
        raw=rsp.read(65537)
        assert len(raw)<=65536 and mime=="application/json"
        def unique(pairs):
            obj={}
            for k,v in pairs:
                assert k not in obj
                obj[k]=v
            return obj
        return rsp.status,mime,json.loads(raw,object_pairs_hook=unique)
    finally:
        conn.close()


def launch(binary,root,db,token,env):
    with socket.socket() as s:
        s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    argv=[str(binary),"api"]
    trace=root/"trace"
    api_env=dict(env,HOME=str(root),DATABASE_URL=db,
        VIDEOROLL_V2_STORAGE_ROOT=str(root),VIDEOROLL_V2_BIND="127.0.0.1:"+str(port),
        VIDEOROLL_V2_INTERNAL_TOKEN=token,VIDEOROLL_V2_YT_DLP="/bin/false",
        VIDEOROLL_V2_WORKERS="1",VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",
        VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",
        VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false")
    log=(root/"api.log").open("wb")
    try:
        p=subprocess.Popen(["strace","-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                            "-o",str(trace),*argv],env=api_env,stdout=log,stderr=log,start_new_session=True)
    except BaseException:
        log.close()
        raise
    instance=(p,log,port,trace,argv)
    try:
        for _ in range(150):
            assert p.poll() is None,"traced API exited before startup"
            try:
                if request(port,"/health")[0]==200:return instance
            except OSError:pass
            time.sleep(.1)
        raise AssertionError("traced API unavailable")
    except BaseException:
        stop(instance)
        raise


def stop(instance):
    p,log,*_=instance
    try:
        os.killpg(p.pid,signal.SIGTERM)
    except ProcessLookupError:pass
    try:p.wait(timeout=8)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid,signal.SIGKILL);p.wait(timeout=5)
    log.close()


def trace_check(instance,pg_socket):
    _,_,_,trace,argv=instance
    lines=[line for path in sorted(trace.parent.glob(trace.name+".*")) for line in path.read_text().splitlines()]
    execs=[line for line in lines if re.search(r"execve(?:at)?\(",line)]
    expected='execve('+json.dumps(argv[0])+', ['+", ".join(json.dumps(a) for a in argv)+'], '
    assert len(execs)==1 and execs[0].startswith(expected) and execs[0].endswith("= 0"),"unexpected process execution"
    conns=[line for line in lines if "connect(" in line]
    allowed='sa_family=AF_UNIX, sun_path='+json.dumps(str(pg_socket/".s.PGSQL.5432"))+'}'
    nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"}'
    assert any(allowed in line for line in conns),"missing private PG connection"
    assert all(allowed in line or (nscd in line and "= -1 ENOENT" in line) for line in conns),"unexpected connection"


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",action="store_true",required=True)
    parser.add_argument("--rust",type=Path,required=True)
    parser.add_argument("--c",type=Path,required=True)
    args=parser.parse_args()
    binaries=[args.rust.resolve(strict=True),args.c.resolve(strict=True)]
    assert binaries[0]!=binaries[1] and all(p.is_file() and p.is_relative_to(ROOT) for p in binaries)
    with tempfile.TemporaryDirectory(prefix="vr-b62-") as tmp:
        root=Path(tmp)
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C"}
        namespace(env)
        pg=PrivatePG(root,env)
        instances=[]
        try:
            db=pg.start()
            token=secrets.token_hex(32)
            for i,binary in enumerate(binaries):
                work=root/str(i);work.mkdir()
                instances.append(launch(binary,work,db,token,env))
            before=pg.snapshot()
            cases=[(PATH,None,DENIED),(PATH,"fixture-wrong",DENIED),
                   (PATH,token,(200,"application/json",EXPECTED)),
                   (PATH+"?fixture=marker",token,(200,"application/json",EXPECTED)),
                   (PATH,token,(200,"application/json",EXPECTED))]
            for path,auth,expected in cases:
                actual=[request(instance[2],path,auth) for instance in instances]
                assert typed(actual[0][2])==typed(actual[1][2])==typed(expected[2])
                assert actual[0][:2]==actual[1][:2]==expected[:2]
                assert pg.snapshot()==before,"private DB changed"
            print("PASS 5 canonical GET Rust/C cases: 2 auth denials, 3 typed DTO responses; private DB unchanged",flush=True)
        finally:
            try:
                for instance in reversed(instances):stop(instance)
                for instance in instances:trace_check(instance,pg.socket)
            finally:pg.close()
        print("PASS exact API argv and private PG Unix-socket-only process traces; owned fixture removed",flush=True)


if __name__=="__main__":
    main()
