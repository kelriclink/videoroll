"""Exercise terminal file removal only under a temporary test root."""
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


def remove(root,key,demote=False):
    kwargs={}
    if demote:
        def become_nobody():
            os.setgid(65534)
            os.setuid(65534)
        kwargs["preexec_fn"]=become_nobody
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_cleanup_file_core_test"),str(root),key],
                                              text=True,timeout=15,**kwargs))


def rust_cleanup(port):
    url=f"http://127.0.0.1:{port}/api/v1/maintenance/storage/cleanup-terminal"
    try:
        response=urlopen(Request(url,method="POST",headers={"x-videoroll-v2-internal-token":f.TOKEN}),timeout=20)
    except HTTPError as error:
        response=error
    with response:
        return response.status,json.load(response)


def add_asset(task,key):
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','failed','rust');
        INSERT INTO assets(id,task_id,kind,storage_key)
        VALUES(gen_random_uuid(),'{task}','video_raw',{f.literal(key)})""")


def main():
    with ExitStack() as stack:
        base=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-file-")))
        base.chmod(0o755)
        rust_root=base/"rust";rust_root.mkdir()
        c_root=base/"c";c_root.mkdir()
        outside=base/"outside";outside.mkdir()
        (outside/"canary").write_text("untouched")
        db=init(base)
        env=dict(f.env_for(base,db),VIDEOROLL_V2_STORAGE_ROOT=str(rust_root),
                 VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
        with patch.object(f,"env_for",return_value=env):
            rust=f.start(f.RUST,base,db)
        stack.callback(f.stop,rust)
        for kind in ("normal","hardlink","missing"):
            task=str(uuid4());key=f"raw/{task}/video.dat"
            for root in (rust_root,c_root):
                parent=root/"raw"/task;parent.mkdir(parents=True)
                if kind!="missing":
                    (parent/"video.dat").write_bytes(b"temporary data")
                    if kind=="hardlink":
                        os.link(parent/"video.dat",root/(task+".link"))
            add_asset(task,key)
            st=(c_root/key).stat() if kind!="missing" else None
            c=remove(c_root,key)
            status,result=rust_cleanup(rust[2])
            assert status==200 and result["matched_tasks"]==1 and result["deleted_objects"]==1,result
            assert c["result"]==(1 if kind=="missing" else 0),c
            expected=st.st_blocks*512 if kind=="normal" else 0
            assert c["bytes"]==expected and result["deleted_bytes"]==expected,(c,result)
            assert not (c_root/key).exists() and not (rust_root/key).exists()
            if kind=="hardlink":
                assert (c_root/(task+".link")).read_bytes()==b"temporary data"
                assert (rust_root/(task+".link")).read_bytes()==b"temporary data"
        print("PASS C/Rust regular, missing and hard-linked files",flush=True)

        for key in ("../outside/canary","/outside/canary","raw/../outside/canary","raw//x"):
            assert remove(c_root,key)["result"]==2,key
        (c_root/"unsafe").symlink_to(outside,target_is_directory=True)
        assert remove(c_root,"unsafe/canary")["result"]==2
        link=c_root/"leaf-link";link.symlink_to(outside/"canary")
        assert remove(c_root,"leaf-link")["result"]==2 and link.is_symlink()
        assert (outside/"canary").read_text()=="untouched"
        print("PASS traversal and symlinks remain untouched",flush=True)

        denied=c_root/"denied";denied.mkdir(mode=0o755)
        child=denied/"locked";child.write_text("keep")
        denied.chmod(0o555)
        for parent in (c_root,base):parent.chmod(0o755)
        if os.geteuid()==0:
            result=remove(c_root,"denied/locked",True)
            assert result["result"]==3 and child.read_text()=="keep",result
            print("PASS unlink permission failure retains file",flush=True)
        denied.chmod(0o755)


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
