#!/usr/bin/env python3
"""Private H1 fixture, disposable actual PG18 only, no active server change."""
import json, pathlib, socket, subprocess, tempfile, time
import dictionary_import_persist_differential as persist
import source_recovery_differential as fixture
from dictionary_import_fd_persist_differential import advisory_lock,wait_for,waiting

BIN=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_import_stream_http_fixture"
B="vr-stream-http-fixture"
def multipart(raw,slug="stream",tail=True,fields=None):
    content=(f'--{B}\r\nContent-Disposition: form-data; name="file"; filename="x.csv"\r\n\r\n'.encode()+raw+b"\r\n")
    for k,v in (fields or {"slug":slug,"max_entries":"1"}).items():
        content+=f'--{B}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode()
    if tail:content+=f"--{B}--\r\n".encode()
    return content
def head(bodylen):
    return (f"POST /import HTTP/1.1\r\nHost: localhost\r\nContent-Type: multipart/form-data; boundary={B}\r\nContent-Length: {bodylen}\r\nConnection: close\r\n\r\n").encode()
def recv(sock):
    data=b""
    while True:
        part=sock.recv(16384)
        if not part:break
        data+=part
    hdr,sep,body=data.partition(b"\r\n\r\n")
    assert sep and hdr.startswith(b"HTTP/1.1"),data[:500]
    assert len(body)==int(next(x.split(b":")[1] for x in hdr.split(b"\r\n") if x.lower().startswith(b"content-length:"))),(hdr,len(body))
    return int(hdr.split()[1]),json.loads(body)
def connect(port):
    return socket.create_connection(("127.0.0.1",port),timeout=30)
def call(port,body,extra=b""):
    with connect(port) as s:
        s.sendall(head(len(body))+body+extra)
        return recv(s)
def health(port):
    with connect(port) as s:
        s.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        return recv(s)
def start(db,root,mode):
    with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    log=(root/"stream.log").open("wb")
    proc=subprocess.Popen([str(BIN),str(port),db,persist.MARKER,str(root/"dictionary"),mode],
        env=dict(persist.env_for(root,db),VR_DICTIONARY_TEST_ONLY="1"),stdout=log,stderr=log)
    for _ in range(100):
        if proc.poll() is not None:break
        try:
            if health(port)[0]==200:return proc,log,port
        except (OSError,AssertionError):pass
        time.sleep(.1)
    fixture.stop((proc,log,port));raise RuntimeError((root/"stream.log").read_text()[-4000:])
def admission_negative(root):
    # A local sentinel proves invalid inputs are rejected BEFORE any connect.
    private=root/"c"/"dictionary"
    with socket.socket() as sentinel,socket.socket() as bind:
        sentinel.bind(("127.0.0.1",0));sentinel.listen();sentinel.settimeout(.12)
        bind.bind(("127.0.0.1",0));port=bind.getsockname()[1]
        db=f"postgresql://postgres:{'a'*32}@127.0.0.1:{sentinel.getsockname()[1]}/postgres"
        good=[str(BIN),str(port),db,persist.MARKER,str(private),"normal"]
        env=dict(persist.env_for(root,db),VR_DICTIONARY_TEST_ONLY="1")
        def reject(index,value,extra=None):
            args=good[:];args[index]=value
            p=subprocess.run(args,env=dict(env,**(extra or {})),capture_output=True,timeout=3)
            assert p.returncode==2,(index,p.returncode)
            try:conn,_=sentinel.accept()
            except TimeoutError:return
            conn.close();raise AssertionError("invalid fixture admission connected to sentinel")
        for candidate in [db+"?host=127.0.0.1",db+"?hostaddr=127.0.0.1",db+"?port=5432",db+"?service=other",db+"?dbname=other",
                          db.replace("postgres:","other:"),db.replace("/postgres","/other"),db.replace("@127.0.0.1:","@127.0.0.1,127.0.0.1:"),
                          db.replace(":"+str(sentinel.getsockname()[1])+"/",":5432/"),db.replace("a"*32,"a"*31)]:reject(2,candidate)
        reject(2,db,{"PGHOSTADDR":"127.0.0.1"});reject(2,db,{"PGSERVICE":"other"});reject(2,db,{"VR_DICTIONARY_TEST_ONLY":"yes"})
        reject(3,"not-a-marker");reject(3,"A"*48);reject(3,"a"*47)
        reject(4,str(root/"r"/"dictionary"));reject(4,str(root/"c"/".."/"c"/"dictionary"));reject(5,"other")
        (root/"c").chmod(0o755)
        try:reject(4,str(private))
        finally:(root/"c").chmod(0o700)
        private.symlink_to(root/"r",target_is_directory=True)
        try:reject(4,str(private))
        finally:private.unlink()
        private.mkdir(mode=0o755)
        try:reject(4,str(private))
        finally:private.rmdir()
    print("invalid DSN/env/marker/root/mode refused before TCP connection",flush=True)

def main():
    instance=None
    try:
        db=fixture.initialize()
        fixture.sql("CREATE TABLE vr_dictionary_import_test_marker(token TEXT PRIMARY KEY); INSERT INTO vr_dictionary_import_test_marker VALUES("+fixture.literal(persist.MARKER)+");")
        with tempfile.TemporaryDirectory(prefix="vr-stream-h1-",dir="/tmp") as tmp:
            root=pathlib.Path(tmp);r=root/"rust";c=root/"c";r.mkdir(mode=0o700);c.mkdir(mode=0o700)
            admission_negative(root)
            # Correct shape but wrong random table marker cannot start listener.
            with socket.socket() as bind:
                bind.bind(("127.0.0.1",0));port=bind.getsockname()[1]
            invalid=subprocess.run([str(BIN),str(port),db,"0"*48,str(c/"dictionary"),"normal"],
                env=dict(persist.env_for(c,db),VR_DICTIONARY_TEST_ONLY="1"),capture_output=True,timeout=6)
            assert invalid.returncode==2 and not (c/"dictionary").exists()
            instance=fixture.start(fixture.RUST,r,db)
            raw=b"word,translation\none,x\n"+(b"ignored,"+b"z"*150+b"\n")*24000
            assert len(raw)>3*1024*1024
            code,expected=persist.rust_call(instance[2],"x.csv",raw,{"slug":"stream","max_entries":"1"})
            assert code==200;state=persist.normalized(persist.raw_state())
            fixture.stop(instance);instance=None;persist.reset()
            instance=start(db,c,"normal");port=instance[2]
            code,result=call(port,multipart(raw))
            assert code==200,(code,result)
            assert {k:v for k,v in result.items() if k not in ("source_id","batch_id")}=={k:v for k,v in expected.items() if k not in ("source_id","batch_id")}
            assert persist.normalized(persist.raw_state())==state
            print("large actual H1/Rust/C PG comparison passed",flush=True)
            before=persist.raw_state();count=persist.archive_count(c)
            bad=multipart(b"one,x\n",tail=False)
            assert call(port,bad)[0]==400
            assert persist.raw_state()==before and persist.archive_count(c)==count
            with connect(port) as s:
                s.sendall(head(len(multipart(raw)))+multipart(raw)[:180000])
                time.sleep(.1)
                assert health(port)[0]==200
                assert call(port,multipart(b"one,x\n",slug="busy"))[0]==503
            time.sleep(.3)
            assert persist.raw_state()==before and persist.archive_count(c)==count
            code,_=call(port,multipart(b"one,x\n",slug="recover"))
            assert code==200
            # A second complete pipelined POST must never dispatch.
            first=multipart(b"one,x\n",slug="pipeline-first");second=multipart(b"one,x\n",slug="pipeline-second")
            # This LWS callback can coalesce bytes beyond the declared CL;
            # the fixture rejects the connection rather than process a second.
            with connect(port) as s:
                s.sendall(head(len(first))+first+head(len(second))+second)
                pipeline=b""
                try:
                    while part:=s.recv(16384):pipeline+=part
                except ConnectionResetError:pass
            time.sleep(.35)
            slugs={x["slug"] for x in persist.raw_state()["sources"]}
            assert "pipeline-second" not in slugs
            assert not pipeline or pipeline.count(b"HTTP/1.1")==1
            print(f"pipeline second never dispatched; first status delivered={bool(pipeline)}",flush=True)
            print("malformed/abort/busy/health/recovery/pipeline passed",flush=True)
            fixture.stop(instance);instance=None
            logtext=(c/"stream.log").read_text()
            assert int(logtext.rsplit("fixture RX pauses=",1)[1].split()[0])>0,"backpressure high watermark not exercised"
            instance=start(db,c,"eagain");port=instance[2]
            before=persist.raw_state();count=persist.archive_count(c)
            assert call(port,multipart(b"one,x\n",slug="eagain"))[0]==500
            assert persist.raw_state()==before and persist.archive_count(c)==count
            assert health(port)[0]==200
            assert call(port,multipart(b"one,x\n",slug="eagain-recover"))[0]==200
            print("EAGAIN no mutation/recovery passed",flush=True)
            fixture.stop(instance);instance=None
            instance=start(db,c,"short");port=instance[2]
            before=persist.raw_state();count=persist.archive_count(c)
            # Pre-header timer via SERVER_NEW_CLIENT_INSTANTIATED proved
            # incompatible on this LWS build. Not asserted as absolute yet.
            # Slow valid incomplete body: same absolute receive deadline.
            started=time.monotonic();body=multipart(raw)
            with connect(port) as s:
                s.sendall(head(len(body))+body[:2000])
                time.sleep(1.8)
                assert s.recv(1)==b""
            assert time.monotonic()-started<3.0
            time.sleep(.15)
            assert persist.raw_state()==before and persist.archive_count(c)==count
            assert health(port)[0]==200 and call(port,multipart(b"one,x\n",slug="timeout-recover"))[0]==200
            print("absolute body deadline and recovery passed",flush=True)
            before=persist.raw_state();count=persist.archive_count(c)
            assert call(port,multipart(b"one,x\n",fields={"slug":"invalid","priority":"bad"}))[0]==400
            assert persist.raw_state()==before and persist.archive_count(c)==count+1
            # Force worker to wait in SQL after durable raw archive publication.
            key=1234567
            fixture.sql(f'''CREATE FUNCTION vr_dict_stream_wait() RETURNS trigger LANGUAGE plpgsql AS $$
               BEGIN IF NEW.term='hold' THEN PERFORM pg_advisory_xact_lock({key}); END IF; RETURN NEW; END $$;
               CREATE TRIGGER vr_dict_stream_wait BEFORE INSERT ON translation_dictionary_entries FOR EACH ROW EXECUTE FUNCTION vr_dict_stream_wait();''')
            try:
                body=multipart(b"hold,x\n",fields={"slug":"deadline-worker","source_lang":"en"})
                with advisory_lock(key),connect(port) as s:
                    s.sendall(head(len(body))+body);wait_for(waiting)
                    assert health(port)[0]==200
                    assert s.recv(1)==b""
                # Worker observes cancellation and rolls back, retains archive.
                time.sleep(.35)
                assert persist.raw_state()==before and persist.archive_count(c)==count+2
                assert call(port,multipart(b"one,x\n",slug="worker-recover"))[0]==200
            finally:
                fixture.sql("DROP TRIGGER vr_dict_stream_wait ON translation_dictionary_entries; DROP FUNCTION vr_dict_stream_wait();")
            print("worker deadline/SQL rollback/retained archive and subsequent admission passed",flush=True)
    finally:
        if instance:fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
