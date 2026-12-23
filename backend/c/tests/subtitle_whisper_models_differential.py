#!/usr/bin/env python3
"""Actual Rust/C configured Whisper inventory and original mkdir behavior.
All model paths are private synthetic env fixtures; never use /models/whisper.
"""
import os
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
P="/subtitle/models"
original_env=fixture.env_for
selected=""
def env_for(root,db):
    return dict(original_env(root,db),SUBTITLE_WHISPER_MODEL_DIR=selected)
fixture.env_for=env_for
def snapshot():
    return fixture.sql("SELECT jsonb_agg(to_jsonb(a) ORDER BY key)::text FROM app_settings a")
def main():
    global selected
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-whisper-models-diff-") as tmp:
            root=pathlib.Path(tmp)
            parent=root/"missing-parent"
            models=parent/" model dir "
            selected=str(models)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            before=snapshot()
            # Neither API auth failure nor standalone HMAC denial may create
            # the missing directory. Then each binary must create it itself.
            for i,prefix,headers in ((0,"/api/v1",read.API),(1,"",read.HEADER),(2,"/api/v1",read.API),(3,"",read.HEADER)):
                assert not parent.exists()
                assert read.call(instances[i][2],prefix+P,{})[0]==401
                if not prefix:assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
                assert not parent.exists()
                assert read.call(instances[i][2],prefix+P,headers)==(200,[])
                assert models.is_dir()
                models.rmdir();parent.rmdir() # synthetic empty fixture only
                # Concurrent create_dir_all calls succeed even if they race.
                with ThreadPoolExecutor(max_workers=2) as pool:
                    replies=list(pool.map(lambda _:read.call(instances[i][2],prefix+P,headers),range(2)))
                assert replies==[(200,[]),(200,[])] and models.is_dir()
                models.rmdir();parent.rmdir()
            assert before==snapshot()
            print("PASS original isolated mkdir and concurrent creation, auth no mkdir",flush=True)
            models.mkdir(parents=True)
            outside=root/"outside";outside.mkdir();(outside/"not-counted").write_bytes(b"x"*100)
            for name,n in (("a-model",5),("Z-model",7),("A-model",8),(".hidden-download",100),("Ω",3),("Ä",2)):
                d=models/name;d.mkdir();(d/"weights.bin").write_bytes(b"x"*n)
            d=models/"A-model"
            (d/"nested").mkdir();(d/"nested"/"data").write_bytes(b"1234")
            (d/".nested-hidden").write_bytes(b"12")
            (d/"dir-link").symlink_to(outside,target_is_directory=True)
            (d/"file-link").symlink_to(outside/"not-counted")
            (models/"symlink-model").symlink_to(outside,target_is_directory=True)
            (models/"not-model.txt").write_text("skip")
            invalid=os.fsencode(models)+b"/raw-\xff"
            os.mkdir(invalid)
            with open(invalid+b"/model.bin","wb") as f:f.write(b"123")
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                a=read.call(instances[ri][2],prefix+P,headers)
                b=read.call(instances[ci][2],prefix+P,headers)
                assert a==b and a[0]==200,(a,b)
                assert [x["name"] for x in a[1]]==sorted(["a-model","Z-model","A-model","Ω","Ä","raw-�"])
                assert {x["name"]:x["size_bytes"] for x in a[1]}=={"a-model":5,"Z-model":7,"A-model":14,"Ω":3,"Ä":2,"raw-�":3}
                assert all(x["path"].startswith(str(models)+"/") for x in a[1])
            assert (outside/"not-counted").stat().st_size==100 and (d/"dir-link").is_symlink()
            assert before==snapshot()
            print("PASS original case-sensitive list, dot filter, nested sizes and symlink exclusion",flush=True)
            for i in reversed(instances):fixture.stop(i)
            instances.clear()
            # A configured symlink points only to the synthetic root, which
            # should preserve its presentation path and not be replaced.
            alias=root/"configured-link";alias.symlink_to(models,target_is_directory=True)
            regular=root/"regular";regular.write_text("not directory")
            invalid_root=root/"missing-target-link";invalid_root.symlink_to(root/"absent-target",target_is_directory=True)
            for selected,expected in ((str(alias),200),(str(regular),500),("",500),(str(invalid_root),500)):
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a[0]==b[0]==expected,(selected,a,b)
                    if expected==200:
                        assert a==b and all(x["path"].startswith(str(alias)+"/") for x in a[1])
                for i in reversed(instances):fixture.stop(i)
                instances.clear()
                print("PASS configured-root shape",repr(selected),expected,flush=True)
            assert alias.is_symlink() and invalid_root.is_symlink() and not (root/"absent-target").exists()
            assert regular.read_text()=="not directory"
            assert before==snapshot()
            print("PASS both actual Rust/C Whisper entries, exact inventory, scoped mkdir only, no DB changes")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
