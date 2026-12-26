#!/usr/bin/env python3
"""Bounded real Rust/C HTTP multipart dictionary import differential.
PG18, random listener ports and temp archives only. No production.
"""
import contextlib
from concurrent.futures import ThreadPoolExecutor
import json
import pathlib
import secrets
import socket
import subprocess
import tempfile
import time
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import dictionary_import_persist_differential as persist

PATH="/subtitle/dictionaries/import"
def form(parts,boundary=None):
    b=boundary or "vr-http-"+secrets.token_hex(8)
    out=bytearray()
    for name,filename,data in parts:
        out.extend(f'--{b}\r\nContent-Disposition: form-data; name="{name}"'.encode())
        if filename is not None:out.extend(f'; filename="{filename}"'.encode())
        out.extend(b"\r\n\r\n");out.extend(data);out.extend(b"\r\n")
    out.extend(f"--{b}--\r\n".encode())
    return bytes(out),"multipart/form-data; boundary="+b
def request(port,prefix,headers,body,media):
    try:
        r=urlopen(Request(f"http://127.0.0.1:{port}{prefix}{PATH}",method="POST",
                         data=body,headers=dict(headers,**{"Content-Type":media})),timeout=40)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:value=json.loads(raw)
        except ValueError:value=raw.decode(errors="replace")
        return r.status,value
def raw_http(port,prefix,headers,body,media_headers,chunked=False):
    with socket.create_connection(("127.0.0.1",port),timeout=10) as s:
        head=f"POST {prefix}{PATH} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n".encode()
        head+=b"".join(k.encode()+b": "+v.encode()+b"\r\n" for k,v in headers.items())
        head+=b"".join(b"Content-Type: "+v+b"\r\n" for v in media_headers)
        if chunked:
            head+=b"Transfer-Encoding: chunked\r\n\r\n"
            raw=b"".join(f"{len(body[i:i+13]):x}\r\n".encode()+body[i:i+13]+b"\r\n" for i in range(0,len(body),13))+b"0\r\n\r\n"
        else:
            head+=f"Content-Length: {len(body)}\r\n\r\n".encode();raw=body
        try:s.sendall(head+raw)
        except (BrokenPipeError,ConnectionResetError):return 0,None
        s.settimeout(40);out=b""
        try:
            while chunk:=s.recv(65536):out+=chunk
        except (ConnectionResetError,socket.timeout):pass
        if not out:return 0,None
        line=out.split(b"\r\n",1)[0]
        try:status=int(line.split()[1])
        except (ValueError,IndexError):return 0,None
        payload=out.split(b"\r\n\r\n",1)[-1]
        try:val=json.loads(payload)
        except ValueError:val=payload.decode(errors="replace")
        return status,val
def pipeline_rejected(port,prefix,headers,body,media):
    def packet(media,body,close):
        return (f"POST {prefix}{PATH} HTTP/1.1\r\nHost: localhost\r\nConnection: {'close' if close else 'keep-alive'}\r\nContent-Type: {media}\r\nContent-Length: {len(body)}\r\n".encode()
            +b"".join(k.encode()+b": "+v.encode()+b"\r\n" for k,v in headers.items())+b"\r\n"+body)
    with socket.create_connection(("127.0.0.1",port),timeout=5) as s:
        s.sendall(packet("application/json",b"malformed first body",False)+packet(media,body,True))
        s.settimeout(5);out=b""
        try:
            while chunk:=s.recv(65536):out+=chunk
        except (ConnectionResetError,socket.timeout):pass
    headers,payload=out.split(b"\r\n\r\n",1)
    assert headers.split(b"\r\n",1)[0].split()[1]==b"400",out
    n=next(int(line.split(b":",1)[1]) for line in headers.split(b"\r\n") if line.lower().startswith(b"content-length:"))
    assert len(payload)==n and payload==b"Invalid boundary for multipart/form-data request",out
    assert b"HTTP/1.1" not in payload
def call(port,prefix,headers,filename,raw,fields):
    body,media=form([("file",filename,raw)]+[(k,None,str(v).encode()) for k,v in fields.items()])
    return request(port,prefix,headers,body,media)
def wait_for(check,timeout=5):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        result=check()
        if result:return result
        time.sleep(.025)
    raise AssertionError("timed out waiting for dictionary worker")
@contextlib.contextmanager
def source_lock():
    label="vr-dict-http-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres",
        "-Atq","-v","ON_ERROR_STOP=1","-c","BEGIN;LOCK TABLE translation_dictionary_sources IN ACCESS EXCLUSIVE MODE;SELECT pg_sleep(60);COMMIT"],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    try:
        pid=wait_for(lambda:fixture.sql(f"""SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid
          WHERE a.application_name='{label}' AND l.relation='translation_dictionary_sources'::regclass AND l.mode='AccessExclusiveLock' AND l.granted"""))
        yield
    finally:
        if pid:fixture.sql(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
def waiting():
    return fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'INSERT INTO translation_dictionary_sources%')")=="t"
def health(port):
    start=time.monotonic();assert read.call(port,"/health",{})[0]==200
    assert time.monotonic()-start<1.0
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-dict-http-") as tmp:
            root=pathlib.Path(tmp);rs=root/"rust";c=root/"c";rs.mkdir();c.mkdir()
            persist.gate="true"
            R=fixture.start(fixture.RUST,rs,db);instances.append(R)
            C=fixture.start(fixture.C,c,db);instances.append(C)
            rp,cp=R[2],C[2]
            # Same complete state/receipt/counters, update/replace/rollback as
            # earlier core test, but both sides now actual multipart HTTP.
            r=persist.run_sequence(lambda f,b,d:call(rp,"/api/v1",read.API,f,b,d),rs)
            n=persist.run_sequence(lambda f,b,d:call(cp,"/api/v1",read.API,f,b,d),c)
            for i,(a,b) in enumerate(zip(r,n)):assert a==b,(i,a,b)
            assert len(r)==len(n)==22
            print("PASS 22 actual dual HTTP import transaction and archive cases")
            rs_srv=root/"rust-service";c_srv=root/"c-service";rs_srv.mkdir();c_srv.mkdir()
            S=read.service(fixture.RUST,rs_srv,db);instances.append(S)
            T=read.service(fixture.C,c_srv,db);instances.append(T)
            count=0
            for endpoints in [(rp,cp,"/api/v1",read.API,rs,c),(S[2],T[2],"",read.HEADER,rs_srv,c_srv)]:
                rport,cport,prefix,headers,rroot,croot=endpoints
                def paired(parts,expected,archive=False,slug=None,media_override=None):
                    nonlocal count
                    outcomes=[]
                    raw,media=form(parts,"quoted-boundary")
                    if media_override:media=media_override
                    for port,directory in [(rport,rroot),(cport,croot)]:
                        persist.reset();old=persist.archive_count(directory)
                        status,data=request(port,prefix,headers,raw,media)
                        assert status==expected,(parts[0][0] if parts else "",status,expected,data)
                        state=persist.raw_state()
                        assert persist.archive_count(directory)==old+int(archive),(status,"archive count",old,persist.archive_count(directory),data)
                        if status==200:
                            assert state["sources"][0]["slug"]==slug
                            assert state["batches"][0]["archive_path"]
                            path=pathlib.Path(state["batches"][0]["archive_path"])
                            assert path.resolve().is_relative_to((directory/"dictionary"/"imports").resolve())
                            assert path.name not in ("..",".")
                            data={k:v for k,v in data.items() if k not in ("source_id","batch_id")}
                            outcomes.append((data,persist.normalized(state),path.name))
                        else:assert not state["sources"] and not state["batches"] and not state["entries"]
                    if outcomes:assert outcomes[0]==outcomes[1],outcomes
                    count+=1
                paired([("name",None,b"first"),("file","../../escape.csv",b"a,b\n"),("name",None,b"last"),
                        ("slug",None,b"duplicate"),("source_lang",None,b"en")],200,True,"duplicate")
                paired([("file","C:\\x\\term.csv",b"a,b\n"),("slug",None,b"windows")],200,True,"windows")
                paired([("file",None,b"a,b\n"),("format_name",None,b"csv"),("slug",None,b"nofilename")],200,True,"nofilename")
                paired([("file","limit.cedict",b"#"+b"x"*(2*1024*1024-1)),("slug",None,b"exact-file-limit")],200,True,"exact-file-limit")
                # Exercise the actual authenticated large-body worker through
                # both gateway and standalone listener, not just the private
                # streaming fixture. A bounded first entry makes this test
                # insensitive to PostgreSQL throughput while all bytes are
                # received, archived and hashed.
                big=b"word,translation\none,x\n"+(b"ignored,"+b"z"*150+b"\n")*24000
                assert len(big)>3*1024*1024
                paired([("file","stream.csv",big),("slug",None,b"large-valid"),("max_entries",None,b"1")],200,True,"large-valid")
                paired([("file","stream.csv",big),("format_name",None,b"unknown")],400,True)
                paired([("file","stream.csv",big),("file","duplicate.csv",b"x,y")],400)

                paired([("file","a.csv",b""),("slug",None,b"empty")],200,True,"empty")
                paired([("file","a.csv",b"a,b\n"),("unknown",None,b"x"*8192),("slug",None,b"unknown")],200,True,"unknown")
                paired([("file","a.csv",b"x,\"line\r\n--quoted-boundarY\"\n"),("slug",None,b"prefix-bytes")],200,True,"prefix-bytes")
                paired([("file","a.csv",b"a,b\n"),("slug",None,b"quoted")],200,True,"quoted",
                       'multipart/form-data; boundary="quoted-boundary"')
                paired([("name",None,b"no file")],400)
                paired([("file","a.csv",b"x,y"),("file","b.csv",b"x,y")],400)
                paired([("file","a.csv",b"x,y"),("unknown",None,b"\xff")],400)
                paired([("file","a.csv",b"x,y"),("unknown",None,b"x"*8193)],413)
                paired([("file","a.csv",b"x,y"),("format_name",None,b"unknown")],400,True)
                paired([("file","a.csv",b"x,y")],400,False,None,"application/json")
                raw,media=form([("file","a.csv",b"x,y"),("slug",None,b"raw")])
                for port,directory in [(rport,rroot),(cport,croot)]:
                    before=persist.raw_state();old=persist.archive_count(directory)
                    for invalid in [b"",raw[:-8],raw.replace(b'Content-Disposition:',b'Content-Disposition:\0',1)]:
                        status,data=request(port,prefix,headers,invalid,media)
                        assert status==400,(status,data,invalid[:30])
                        assert persist.raw_state()==before and persist.archive_count(directory)==old
                    # Auth runs before upload side effects, missing credentials.
                    result=request(port,prefix,{},raw,media)
                    assert result[0]==401,result
                    assert persist.raw_state()==before and persist.archive_count(directory)==old
                before=persist.raw_state();old=persist.archive_count(croot)
                pipeline_rejected(cport,prefix,headers,raw,media)
                assert persist.raw_state()==before and persist.archive_count(croot)==old
                # First valid MIME wins. Invalid raw NUL in first/later field
                # is refused/transport-closed in C with NO archive mutation.
                persist.reset()
                old=persist.archive_count(croot)
                status,data=raw_http(cport,prefix,headers,raw,[media.encode(),b"application/json"])
                assert status==200,(status,data)
                assert persist.archive_count(croot)==old+1
                before=persist.raw_state();old=persist.archive_count(croot)
                for h in [[media.encode()+b"\0bad"],[media.encode(),b"application/json\0bad"],
                          [media.encode()+b"; bad=;q=x"],[media.encode()+b"; boundary=duplicate"],
                          [b'multipart/form-data; boundary="quoted-boundary"\t']]:
                    status,data=raw_http(cport,prefix,headers,raw,h)
                    assert status in (0,400),(status,data)
                    assert persist.raw_state()==before and persist.archive_count(croot)==old
                for ambiguous in [dict(headers,**{"Transfer-Encoding":"chunked"}),dict(headers,**{"Content-Length":str(len(raw)+1)})]:
                    status,data=raw_http(cport,prefix,ambiguous,raw,[media.encode()])
                    assert status in (0,400),("ambiguous framing",status,data)
                    assert persist.raw_state()==before and persist.archive_count(croot)==old
                # Announced oversized body is refused at headers before
                # allocation, even if the client sends no body.
                with socket.create_connection(("127.0.0.1",cport),timeout=5) as sock:
                    head=f"POST {prefix}{PATH} HTTP/1.1\r\nHost: localhost\r\nContent-Length: {513*1024*1024+1}\r\nContent-Type: {media}\r\nConnection: close\r\n".encode()+b"".join(k.encode()+b": "+v.encode()+b"\r\n" for k,v in headers.items())+b"\r\n"
                    sock.sendall(head);sock.settimeout(5);out=b""
                    try:
                        while chunk:=sock.recv(65536):out+=chunk
                    except (ConnectionResetError,socket.timeout):pass
                    assert out.split(b"\r\n",1)[0].split()[1]==b"413",out
                assert persist.raw_state()==before and persist.archive_count(croot)==old
                # C-only bounded scopes; never silent partial import.
                for parts in [[("file","a.csv",b"x,y")]+[(str(i),None,b"x") for i in range(129)],
                              [("file","a.csv",big)]+[(str(i),None,b"x") for i in range(129)]]:
                    body,m=form(parts);status,data=request(cport,prefix,headers,body,m)
                    assert status==413,(status,data)
                    assert persist.raw_state()==before and persist.archive_count(croot)==old
                # Disconnect during streaming before the final boundary. A
                # valid archive must not be installed; the worker retains
                # its reservation until all receive cleanup has drained.
                incomplete,large_media=form([("file","abort.csv",big),("slug",None,b"large-abort")])
                with socket.create_connection(("127.0.0.1",cport),timeout=5) as sock:
                    head=(f"POST {prefix}{PATH} HTTP/1.1\r\nHost: localhost\r\nContent-Type: {large_media}\r\nContent-Length: {len(incomplete)}\r\n".encode()
                          +b"".join(k.encode()+b": "+v.encode()+b"\r\n" for k,v in headers.items())+b"\r\n")
                    sock.sendall(head+incomplete[:128*1024]);time.sleep(.1)
                    assert read.call(cport,"/health",{})[0]==200
                    assert request(cport,prefix,headers,raw,media)[0]==503
                # Require actual admission recovery rather than only a sleep.
                def recovered():
                    # An invalid but fully framed upload consumes no archive.
                    probe,probe_media=form([("name",None,b"probe-without-file")])
                    result=request(cport,prefix,headers,probe,probe_media)
                    assert result[0] in (400,503),result
                    return result[0]==400
                wait_for(recovered,timeout=8)
                assert persist.raw_state()==before and persist.archive_count(croot)==old
                # Rust accepts chunked streaming; local LWS request-body
                # completion did not. C must explicitly refuse and never
                # reserve admission/archive raw transfer framing.
                persist.reset()
                old=persist.archive_count(rroot)
                status,data=raw_http(rport,prefix,headers,raw,[media.encode()],chunked=True)
                assert status==200,("Rust chunked",status,data)
                assert persist.archive_count(rroot)==old+1
                before=persist.raw_state();old=persist.archive_count(croot)
                status,data=raw_http(cport,prefix,headers,raw,[media.encode()],chunked=True)
                assert status in (0,400),("C chunked",status,data)
                assert persist.raw_state()==before and persist.archive_count(croot)==old
            print(f"PASS {count} extra real multipart API/HMAC paired cases plus auth, NUL, resources and framing")
            # Admission is also reserved before complete body; a slow
            # authorized peer cannot occupy another slot or mutate storage.
            persist.reset();before=persist.raw_state();old=persist.archive_count(c)
            body,media=form([("file","slow.csv",b"slow,x"),("slug",None,b"slow")])
            with socket.create_connection(("127.0.0.1",cp),timeout=5) as sock:
                head=f"POST /api/v1{PATH} HTTP/1.1\r\nHost: localhost\r\nContent-Type: {media}\r\nContent-Length: {len(body)}\r\nx-videoroll-v2-internal-token: {fixture.TOKEN}\r\n\r\n".encode()
                sock.sendall(head+body[:7]);time.sleep(.1)
                health(cp)
                assert call(cp,"/api/v1",read.API,"busy.csv",b"x,y",{"slug":"busy"})[0]==503
                assert persist.raw_state()==before and persist.archive_count(c)==old
            time.sleep(.2)
            assert call(cp,"/api/v1",read.API,"after-slow.csv",b"x,y",{"slug":"after-slow"})[0]==200
            # Hold the source lock, confirm active one-per-listener worker,
            # responsive health/readiness, no second receipt and rollback on disconnect.
            persist.reset();old=persist.archive_count(c);before=persist.raw_state()
            body,media=form([("file","cancel.csv",b"one,x\n"),("slug",None,b"cancel")])
            sock=socket.create_connection(("127.0.0.1",cp),timeout=5)
            try:
                with source_lock():
                    head=f"POST /api/v1{PATH} HTTP/1.1\r\nHost: localhost\r\nContent-Type: {media}\r\nContent-Length: {len(body)}\r\nx-videoroll-v2-internal-token: {fixture.TOKEN}\r\nConnection: close\r\n\r\n".encode()
                    sock.sendall(head+body);wait_for(waiting,timeout=2.5)
                    health(cp);assert read.call(cp,"/ready",{})[0]==200
                    second=call(cp,"/api/v1",read.API,"second.csv",b"two,y",{"slug":"second"})
                    assert second[0]==503,second
                    assert persist.archive_count(c)==old+1
                    sock.close();time.sleep(.15)
                # Terminate lock before SQL deadline; cancellation must roll back.
                wait_for(lambda:not waiting())
                wait_for(lambda:read.call(cp,"/health",{})[0]==200)
                time.sleep(.25)
                assert persist.raw_state()==before
                good=call(cp,"/api/v1",read.API,"next.csv",b"next,y",{"slug":"next"})
                assert good[0]==200,good
            finally:sock.close()
            # Symlink to unrelated temp directory must never be traversed.
            outside=root/"outside";outside.mkdir();(outside/"sentinel").write_text("unchanged")
            symlink_root=root/"symlink";symlink_root.mkdir();(symlink_root/"dictionary").mkdir()
            (symlink_root/"dictionary"/"imports").symlink_to(outside,target_is_directory=True)
            U=fixture.start(fixture.C,symlink_root,db);instances.append(U)
            before=persist.raw_state()
            result=call(U[2],"/api/v1",read.API,"x.csv",b"x,y",{"slug":"symlink"})
            assert result[0]==500,result
            assert persist.raw_state()==before and [p.name for p in outside.iterdir()]==["sentinel"] and (outside/"sentinel").read_text()=="unchanged"
            # Disabled gate, valid MIME, no archive before receive.
            persist.gate="false";disabled=root/"disabled";disabled.mkdir()
            D=fixture.start(fixture.C,disabled,db);instances.append(D)
            assert call(D[2],"/api/v1",read.API,"x.csv",b"x,y",{"slug":"disabled"})[0]==409
            assert persist.archive_count(disabled)==0 and persist.raw_state()==before
            print("PASS cancellation rollback, retained archive, one admission, health/spare DB, symlink and disabled gate")
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
