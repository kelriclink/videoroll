#!/usr/bin/env python3
"""Isolated deterministic PostgreSQL lock tests for nonblocking queue HTTP."""
import contextlib
import pathlib
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write

BROKER="/subtitle/task_queue/broker"
SETTING="/subtitle/task_queue/settings"
def wait_for(fn,seconds=4):
    until=time.monotonic()+seconds
    while time.monotonic()<until:
        value=fn()
        if value:return value
        time.sleep(.05)
    raise AssertionError("condition timed out")
@contextlib.contextmanager
def locked(table):
    assert table in ("operation_inbox","app_settings","translation_knowledge_items")
    label="vr-queue-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres",
        "-Atq","-v","ON_ERROR_STOP=1","-c",f"BEGIN;LOCK TABLE {table} IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(60);COMMIT;"],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    try:
        pid=wait_for(lambda:fixture.sql(f"""SELECT a.pid FROM pg_stat_activity a JOIN pg_locks l ON l.pid=a.pid
             WHERE a.application_name='{label}' AND l.relation='{table}'::regclass AND l.mode='AccessExclusiveLock' AND l.granted"""))
        yield
    finally:
        if pid: fixture.sql(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
def waiting(prefix):
    return fixture.sql(f"""SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE '{prefix}%'""")!="0"
def health(port):
    start=time.monotonic()
    assert read.call(port,"/health",{})[0]==200
    assert time.monotonic()-start<1.0
def seed():
    fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('workflow.youtube_download_concurrency','{\"max_concurrent\":3}',7) "
                "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
def value():
    return fixture.sql("SELECT value_json->>'max_concurrent' FROM app_settings WHERE key='workflow.youtube_download_concurrency'")
def put(port,prefix,header,n):
    return write.call(port,prefix+SETTING,"PUT",{"max_concurrent":n},header)
def raw_disconnect(port,prefix,header):
    body=b'{"max_concurrent":16}'
    headers="".join(f"{k}: {v}\r\n" for k,v in header.items())
    request=(f"PUT {prefix}{SETTING} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
             f"Content-Type: application/json\r\nContent-Length: {len(body)}\r\n{headers}\r\n").encode()+body
    with socket.create_connection(("127.0.0.1",port)) as sock:
        sock.sendall(request)
        time.sleep(.2)
        # Prove it was admitted as the waiting job before disconnecting,
        # rather than merely dropping a request that never reached LWS.
        assert read.call(port,prefix+BROKER,header)==(503,{"detail":"queue service busy"})
def main():
    instances=[]
    try:
        db=fixture.initialize()
        write.gate="true"
        with tempfile.TemporaryDirectory(prefix="vr-queue-async-") as tmp:
            root=pathlib.Path(tmp)
            instances=[fixture.start(fixture.C,root,db),read.service(fixture.C,root,db)]
            for instance,prefix,headers in zip(instances,("/api/v1",""),(read.API,read.HEADER)):
                proc,log,port=instance
                with ThreadPoolExecutor(max_workers=4) as pool:
                    # One active + one waiting, third fail-closed. While SQL is
                    # lock-blocked, a health request remains responsive.
                    with locked("operation_inbox"):
                        a=pool.submit(read.call,port,prefix+BROKER,headers)
                        wait_for(lambda:waiting("WITH current_jobs AS"))
                        b=pool.submit(read.call,port,prefix+BROKER,headers)
                        time.sleep(.2)
                        health(port)
                        saturated=read.call(port,prefix+BROKER,headers)
                        assert saturated==(503,{"detail":"queue service busy"}),saturated
                        assert a.result(timeout=8)[0]==500
                        assert b.result(timeout=8)[0]==500
                        health(port)
                    assert read.call(port,prefix+BROKER,headers)[0]==200
                    print("PASS broker lock, responsive health, capacity, timeout/recovery",prefix,flush=True)
                    seed()
                    with locked("app_settings"):
                        pending=pool.submit(put,port,prefix,headers,8)
                        wait_for(lambda:waiting("INSERT INTO app_settings(key,value_json,version)"))
                        health(port)
                        assert pending.result(timeout=6)[0]==500
                    assert value()=="3"
                    # Committed setting followed by snapshot timeout retains
                    # the write (same separation as original).
                    with locked("operation_inbox"):
                        pending=pool.submit(put,port,prefix,headers,9)
                        wait_for(lambda:waiting("WITH legacy AS"))
                        health(port)
                        assert pending.result(timeout=6)[0]==500
                    assert value()=="9"
                    assert put(port,prefix,headers,4)[0]==200 and value()=="4"
                    print("PASS PUT lock rollback, committed-before-snapshot failure, health",prefix,flush=True)
                    seed()
                    with locked("operation_inbox"):
                        pending=pool.submit(read.call,port,prefix+BROKER,headers)
                        wait_for(lambda:waiting("WITH current_jobs AS"))
                        raw_disconnect(port,prefix,headers)
                        assert pending.result(timeout=6)[0]==500
                    time.sleep(.3)
                    assert value()=="3","cancelled queued mutation changed setting"
                    assert put(port,prefix,headers,5)[0]==200 and value()=="5"
                    print("PASS disconnected queued PUT no mutation, slot recovered",prefix,flush=True)
                    # Shutdown while an isolated PostgreSQL lock is held. The
                    # scoped statement timeout releases the running worker.
                    with locked("operation_inbox"):
                        pending=pool.submit(read.call,port,prefix+BROKER,headers)
                        wait_for(lambda:waiting("WITH current_jobs AS"))
                        start=time.monotonic();proc.terminate()
                        proc.wait(timeout=5)
                        assert time.monotonic()-start<5 and proc.returncode==0
                        try:pending.result(timeout=5)
                        except (OSError,ValueError):pass
                    log.close()
                    print("PASS graceful shutdown while query blocked",prefix,flush=True)
            instances.clear()
            print("PASS both C entries nonblocking queue requests, bounded lanes and DB timeout, clean shutdown")
    finally:
        for i in reversed(instances):
            if i[0].poll() is None:fixture.stop(i)
            elif not i[1].closed:i[1].close()
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
