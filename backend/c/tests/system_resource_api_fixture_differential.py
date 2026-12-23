#!/usr/bin/env python3
"""Actual test-only LWS resource listener in private net/mount/PID namespace.
Original Rust full synthetic oracle, no production API/auth/WS activation.
"""
import concurrent.futures,json,os,socket,subprocess,sys,tempfile,threading,time
from pathlib import Path
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from system_resource_envelope_differential import REPO,ORACLE,make,mount_synthetic
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_api_fixture_test"
TOKEN={"x-vr-fixture-token":"synthetic-only"}
def request(port,path,auth=True):
    try:r=urlopen(Request(f"http://127.0.0.1:{port}"+path,headers=TOKEN if auth else {}),timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.loads(r.read())
def inside(root,rust,c,hostns,hostpid,hostnet):
    ns=os.readlink("/proc/self/ns/mnt");pidns=os.readlink("/proc/self/ns/pid");netns=os.readlink("/proc/self/ns/net")
    assert ns!=hostns and pidns!=hostpid and netns!=hostnet
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    mounted=mount_synthetic(root,ns,pidns,netns)
    key="V/dev/dri/renderD128"
    original=json.loads(subprocess.check_output([str(rust),key],cwd=root,env={"PATH":str(mounted)}))
    quota=root/"cg/team/job/cpu.max"
    quota.write_text("100000 100000")
    refreshed=json.loads(subprocess.check_output([str(rust),key],cwd=root,env={"PATH":str(mounted)}))
    quota.write_text("200000 100000")
    assert original["http"]["cpu"]["cores"]==min(2,len(os.sched_getaffinity(0)))
    assert refreshed["http"]["cpu"]["cores"]==1
    # Deliberately slow synthetic commands; no actual sleeps in event loop.
    for binary in (root/"bin/df",root/"bin/nvidia-smi"):
        text=binary.read_text().replace("case ","printf 'synthetic\\n' >> probe.log\n/bin/sleep 0.35\ncase ",1)
        binary.write_text(text);binary.chmod(0o700)
    log=root/"probe.log"
    def count():return len(log.read_text().splitlines()) if log.exists() else 0
    def wait_count(n):
        for _ in range(200):
            if count()>=n:return
            time.sleep(.01)
        raise AssertionError(("fake collector not entered",n,count()))
    with socket.socket() as s:
        s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    assert port not in (18080,18087)
    logfile=(root/"fixture.log").open("wb")
    args=[str(c),str(root),str(mounted),ns,key,netns,str(port)]
    server=subprocess.Popen(args,cwd=root,env={},stdout=logfile,stderr=logfile)
    try:
        for _ in range(100):
            assert server.poll() is None,(root/"fixture.log").read_text()[-2000:]
            try:
                if request(port,"/health",False)==(200,{"status":"synthetic-only"}):break
            except OSError:pass
            time.sleep(.03)
        else:raise AssertionError("fixture listener absent")
        assert request(port,"/api/v1/system/resources",False)[0]==401 and count()==0
        assert request(port,"/other",False)[0]==404
        barrier=threading.Barrier(5)
        paths=["/api/v1/system/resources","/fixture/resource-event","/api/v1/system/resources","/fixture/resource-event"]
        def work(path):barrier.wait(timeout=3);return request(port,path)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            jobs=[pool.submit(work,path) for path in paths];barrier.wait(timeout=3)
            wait_count(1);time.sleep(.15)
            start=time.monotonic();assert request(port,"/health",False)==(200,{"status":"synthetic-only"})
            assert time.monotonic()-start<.5 and not all(x.done() for x in jobs)
            assert request(port,"/api/v1/system/resources")[0]==503
            for path,job in zip(paths,jobs):
                status,body=job.result(timeout=8)
                assert status==200 and body==original["event" if path.endswith("event") else "http"],(path,status,body)
        assert count()==4,count() # one NVIDIA pair + one df pair
        assert request(port,"/fixture/resource-event")== (200,original["event"]) and count()==4
        # Change only the private synthetic quota. Existing cache stays
        # stable, expired full snapshot recomputes native affinity/quota.
        quota.write_text("100000 100000")
        assert request(port,"/fixture/resource-event")== (200,original["event"])
        # Full cache expires, NVIDIA remains fresh; disconnect in active df.
        time.sleep(3.15)
        peer=socket.create_connection(("127.0.0.1",port),timeout=2)
        peer.sendall((f"GET /api/v1/system/resources HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nx-vr-fixture-token: synthetic-only\r\nConnection: close\r\n\r\n").encode())
        wait_count(5);peer.close()
        time.sleep(.15)
        start=time.monotonic();assert request(port,"/health",False)[0]==200
        assert time.monotonic()-start<.5
        status,body=request(port,"/api/v1/system/resources")
        assert status==200 and body==refreshed["http"]
        assert count()>=7,count() # canceled sample not cached; new df pair
        assert request(port,"/fixture/resource-event")== (200,refreshed["event"])
    finally:
        if server.poll() is None:server.terminate()
        try:server.wait(timeout=12)
        except subprocess.TimeoutExpired:
            server.kill();server.wait();raise
        logfile.close()
    assert server.returncode==0,(server.returncode,(root/"fixture.log").read_text()[-2000:])
    # Separate fresh listener: shutdown while actual delayed fixture work
    # is active, not merely after all responses have resolved.
    baseline=count()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port2=sock.getsockname()[1]
    assert port2 not in (18080,18087)
    args[-1]=str(port2)
    with (root/"shutdown.log").open("wb") as out:
        server=subprocess.Popen(args,cwd=root,env={},stdout=out,stderr=out)
        try:
            for _ in range(100):
                assert server.poll() is None
                try:
                    if request(port2,"/health",False)[0]==200:break
                except OSError:pass
                time.sleep(.03)
            else:raise AssertionError("second fixture listener absent")
            peer=socket.create_connection(("127.0.0.1",port2),timeout=2)
            try:
                peer.sendall((f"GET /api/v1/system/resources HTTP/1.1\r\nHost: 127.0.0.1:{port2}\r\nx-vr-fixture-token: synthetic-only\r\nConnection: close\r\n\r\n").encode())
                wait_count(baseline+1)
                before=time.monotonic();server.terminate()
                assert server.wait(timeout=5)==0 and time.monotonic()-before<3.0
            finally:peer.close()
        finally:
            if server.poll() is None:server.kill();server.wait()

def main():
    libs=[Path(os.environ[k]).resolve() for k in ("VIDEOROLL_SERDE_JSON_RLIB","VIDEOROLL_TOKIO_RLIB")]
    assert all(lib.is_file() for lib in libs)
    with tempfile.TemporaryDirectory(prefix="vr-resource-probe-envelope-api-",dir="/tmp") as tmp:
        top=Path(tmp);source=top/"oracle.rs";source.write_text(ORACLE);rust=top/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={libs[0]}","--extern",f"tokio={libs[1]}","-L",f"dependency={libs[0].parent}","-o",str(rust)],check=True)
        root=top/"case";root.mkdir();make(root,{})
        host=[os.readlink("/proc/self/ns/"+x) for x in ("mnt","pid","net")]
        subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private","--pid","--fork","--mount-proc","--net",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),*host],check=True)
    print("PASS private synthetic LWS full JSON original Rust match, 4 concurrent cached callers, responsive health, busy/auth, disconnect/retry and active shutdown/drain")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5],sys.argv[6],sys.argv[7])
    else:main()
