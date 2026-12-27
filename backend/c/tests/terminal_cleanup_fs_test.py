"""Compare read-only orphan discovery with actual Rust on private data."""
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4
import json
import os
import subprocess
import tempfile

import source_recovery_differential as f
from bilibili_p2_admission_differential import init

P="/api/v1/maintenance/storage/cleanup-terminal"
PREFIXES=("raw","final","sub","work","log","meta","dub")


def scan(root,task):
    binary=f.C.parent/"vr_terminal_cleanup_fs_core_test"
    return json.loads(subprocess.check_output([str(binary),str(root),task],text=True,timeout=30))


def request(port):
    try:
        result=urlopen(Request(f"http://127.0.0.1:{port}{P}",method="POST",
                               headers={"x-videoroll-v2-internal-token":f.TOKEN}),timeout=30)
    except HTTPError as error:
        result=error
    with result:
        return result.status,json.load(result)


def make_file(root,key,value=b"sample"):
    path=root/key
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(value)
    return path


def add_task(task):
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
          f"VALUES('{task}','local','own','failed','rust')")


def main():
    with ExitStack() as stack:
        root=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-fs-")))
        storage=root/"storage";storage.mkdir()
        outside=root/"outside";outside.mkdir()
        (outside/"canary").write_text("keep")
        db=init(root)
        env=dict(f.env_for(root,db),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
                 VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
        with patch.object(f,"env_for",return_value=env):
            rust=f.start(f.RUST,root,db)
        stack.callback(f.stop,rust)

        task=str(uuid4());add_task(task)
        keys=[f"raw/{task}/nested/movie.dat",f"final/{task}/中文.dat",f"sub/{task}/caption.srt"]
        for key in keys:make_file(storage,key)
        other=str(uuid4())
        canary=make_file(storage,f"raw/{other}/preserved.dat",b"other")
        observed=scan(storage,task)
        assert observed["ok"] and observed["keys"]==sorted(keys),observed
        plan_env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db)
        plan=json.loads(subprocess.check_output(
            [str(f.C.parent/"vr_terminal_cleanup_plan_core_test"),task,*observed["keys"]],
            env=plan_env,text=True,timeout=15))
        assert plan["ok"] and plan["fenced"],plan
        assert {r["key"]:(r["kind"],r["explicit"]) for r in plan["keys"]}=={
            key:(1,False) for key in keys},plan
        assert all((storage/key).exists() for key in keys)
        status,result=request(rust[2])
        assert status==200 and result["matched_tasks"]==1 and result["deleted_objects"]==len(keys),result
        assert all(not (storage/key).exists() for key in keys)
        assert canary.read_bytes()==b"other"
        assert scan(storage,task)=={"ok":True,"keys":[]}
        print("PASS C orphan keys match files removed by actual Rust",flush=True)

        task=str(uuid4());add_task(task)
        safe=make_file(storage,f"raw/{task}/safe",b"safe")
        (safe.parent/"external").symlink_to(outside,target_is_directory=True)
        assert scan(storage,task)=={"ok":False,"keys":[]}
        status,result=request(rust[2])
        assert status==200 and result["matched_tasks"]==0 and safe.read_bytes()==b"safe",result
        assert (outside/"canary").read_text()=="keep"
        (safe.parent/"external").unlink()
        print("PASS symlink blocks whole task without following target",flush=True)

        task=str(uuid4());add_task(task)
        folder=storage/"raw"/task;folder.mkdir(parents=True)
        for i in range(1001):
            (folder/f"file-{i:04}").touch()
        assert scan(storage,task)=={"ok":False,"keys":[]}
        status,result=request(rust[2])
        assert status==200 and len(list(folder.iterdir()))==1001,result
        print("PASS over-1000 file task remains intact",flush=True)

        task=str(uuid4())
        first=make_file(storage,f"log/{task}/first",b"linked")
        os.link(first,first.parent/"second")
        result=scan(storage,task)
        assert result["ok"] and len(result["keys"])==2,result
        badroot=root/"badroot";badroot.mkdir()
        (badroot/"raw").symlink_to(outside,target_is_directory=True)
        assert scan(badroot,task)=={"ok":False,"keys":[]}
        print("PASS hard links are enumerated and namespace symlinks rejected",flush=True)
        assert (outside/"canary").read_text()=="keep"


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
