"""Compare durable pending-delete receipts with actual Rust cleanup."""
from contextlib import ExitStack
from datetime import datetime, timezone
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import hashlib
import json
import os
import socket
import shutil
import subprocess
import tempfile
import time

import source_recovery_differential as f
from bilibili_p2_admission_differential import init


def core(db,mode,key):
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_pending_record_core_test"),mode,key],
                                              env=env,text=True,timeout=10))


def setting(key):
    name="storage.pending_delete."+hashlib.sha256(("filesystem\0"+key).encode()).hexdigest()
    raw=f.sql("SELECT value_json FROM app_settings WHERE key="+f.literal(name))
    return name,json.loads(raw) if raw else None


def start_demoted(root,db,storage,source=None,label="rust"):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        port=sock.getsockname()[1]
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",
             VIDEOROLL_V2_STORAGE_ROOT=str(storage),VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
    log=(root/("demoted-"+label+".log")).open("wb")
    def demote():
        os.setgid(65534)
        os.setuid(65534)
    binary=root/(label+"-permission-test")
    shutil.copyfile(source or f.RUST,binary)
    binary.chmod(0o755)
    proc=subprocess.Popen([str(binary),"api"],env=env,stdout=log,stderr=log,preexec_fn=demote)
    for _ in range(100):
        if proc.poll() is not None:
            log.close()
            raise RuntimeError((root/("demoted-"+label+".log")).read_text()[-1200:])
        try:
            if f.request(port,"/health")[0]==200:
                return proc,log,port
        except OSError:
            pass
        time.sleep(.1)
    raise RuntimeError("isolated Rust listener failed to start")


def main():
    if os.geteuid()!=0:
        raise RuntimeError("this isolated fixture requires setuid to test unlink permission failure")
    with ExitStack() as stack:
        root=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-pending-record-")))
        root.chmod(0o755)
        storage=root/"storage";storage.mkdir(mode=0o777);storage.chmod(0o777)
        task=str(uuid4());key=f"raw/{task}/video.dat"
        parent=storage/"raw"/task;parent.mkdir(parents=True)
        (parent/"video.dat").write_text("preserve")
        parent.chmod(0o555)
        db=init(root)
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
             VALUES('{task}','local','own','failed','rust');
             INSERT INTO assets(id,task_id,kind,storage_key)
             VALUES(gen_random_uuid(),'{task}','video_raw','{key}')""")
        rust=start_demoted(root,db,storage);stack.callback(f.stop,rust)
        url=f"http://127.0.0.1:{rust[2]}/api/v1/maintenance/storage/cleanup-terminal"
        try:
            response=urlopen(Request(url,method="POST",headers={"x-videoroll-v2-internal-token":f.TOKEN}),timeout=20)
        except HTTPError as error:
            response=error
        with response:
            status,result=response.status,json.load(response)
        assert status==200 and result["pending_objects"]==1 and result["deleted_objects"]==0,result
        assert (parent/"video.dat").read_text()=="preserve"
        name,rust_value=setting(key)
        assert rust_value and rust_value["storage_key"]==key,rust_value
        assert rust_value["bucket"]=="filesystem" and rust_value["reason"]=="terminal_task_resource_cleanup"
        assert f.sql("SELECT count(*) FROM assets WHERE task_id="+f.literal(task)+"::uuid")=="0"
        f.sql("DELETE FROM app_settings WHERE key="+f.literal(name))
        assert core(db,"rollback",key)["ok"] and setting(key)[1] is None
        assert core(db,"commit",key)["ok"]
        _,c_value=setting(key)
        assert {k:v for k,v in c_value.items() if k!="requested_at"}=={
            k:v for k,v in rust_value.items() if k!="requested_at"},(rust_value,c_value)
        requested=datetime.fromisoformat(c_value["requested_at"])
        assert abs((datetime.now(timezone.utc)-requested).total_seconds())<10
        assert core(db,"commit",key)["ok"]
        assert f.sql("SELECT count(*) FROM app_settings WHERE key="+f.literal(name))=="1"
        assert not core(db,"commit","../unsafe")["ok"]
        assert (parent/"video.dat").read_text()=="preserve"
        # Re-run the same physical permission failure through the C HTTP API.
        f.stop(rust)
        f.sql("DELETE FROM app_settings WHERE key="+f.literal(name))
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','video_raw','{key}')")
        c=start_demoted(root,db,storage,f.C,"c")
        try:
            c_url=f"http://127.0.0.1:{c[2]}/api/v1/maintenance/storage/cleanup-terminal"
            try:
                c_response=urlopen(Request(c_url,method="POST",headers={"x-videoroll-v2-internal-token":f.TOKEN}),timeout=20)
            except HTTPError as error:
                c_response=error
            with c_response:
                c_status,c_result=c_response.status,json.load(c_response)
            assert c_status==200 and c_result==result,(c_status,c_result,result)
            _,c_http_value=setting(key)
            assert {k:v for k,v in c_http_value.items() if k!="requested_at"}=={
                k:v for k,v in rust_value.items() if k!="requested_at"}
            assert f.sql("SELECT count(*) FROM assets WHERE task_id="+f.literal(task)+"::uuid")=="0"
            assert (parent/"video.dat").read_text()=="preserve"
        finally:f.stop(c)
        print("PASS actual Rust and C HTTP failed-unlink receipts match",flush=True)
        print("PASS actual Rust failed-unlink receipt matches C upsert",flush=True)
        print("PASS transaction rollback, repeated upsert and invalid key",flush=True)
        parent.chmod(0o755)


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
