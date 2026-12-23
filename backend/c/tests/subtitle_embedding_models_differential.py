#!/usr/bin/env python3
"""Actual Rust/C configured-root model inventory. Synthetic paths only."""
import json
import os
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
P="/subtitle/embedding/models"
SECRET="synthetic-key-not-in-inventory"
def seed(path):
    data=json.dumps({"rag_embedding_model_dir":str(path),"rag_embedding_openai":{"api_key_enc":SECRET}},ensure_ascii=False).replace("'","''")
    fixture.sql(f"""INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate','{data}',5)
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=5""")
def snapshot():
    return fixture.sql("SELECT to_jsonb(a)::text FROM app_settings a WHERE key='subtitle.translate'")
def main():
    instances=[]
    try:
        db=fixture.initialize()
        async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-embedding-models-diff-") as tmp:
            root=pathlib.Path(tmp)
            models=root/" model root ";models.mkdir()
            outside=root/"outside";outside.mkdir()
            (outside/"bigfile").write_bytes(b"x"*500)
            for name,size in [("b-model",5),("A-model",7),("a-model",8),(".hidden",3),("Ω",9),("Ä",11)]:
                d=models/name;d.mkdir();(d/"weights.bin").write_bytes(b"x"*size)
            a=models/"A-model";b=models/"b-model"
            (a/"nested").mkdir();(a/"nested"/"data.bin").write_bytes(b"abcd")
            (a/"sparse.bin").touch()
            with (a/"sparse.bin").open("r+b") as f:f.truncate(1024*1024)
            os.link(a/"weights.bin",a/"hardlink")
            (a/"file-link").symlink_to(outside/"bigfile")
            (a/"dir-link").symlink_to(outside,target_is_directory=True)
            (a/"cycle").symlink_to(a,target_is_directory=True)
            os.mkfifo(b/"fifo")
            (models/"outside-link").symlink_to(outside,target_is_directory=True)
            (models/"regular-root").write_bytes(b"not a model")
            invalid=os.fsencode(models)+b"/bad-\xff"
            os.mkdir(invalid)
            with open(invalid+b"/model.bin","wb") as f:f.write(b"invalid-name")
            link=root/"configured-link";link.symlink_to(models,target_is_directory=True)
            # No code should stat or list real default /models/embeddings.
            # Every HTTP case selects a unique synthetic configured root.
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            def paired(path,expected_status=200):
                seed(path);before=snapshot()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    x=read.call(instances[ri][2],prefix+P,headers)
                    y=read.call(instances[ci][2],prefix+P,headers)
                    assert x[0]==y[0]==expected_status,(path,x,y)
                    if expected_status==200:
                        assert x==y,(path,x,y)
                        assert SECRET not in repr(x) and SECRET not in repr(y)
                        if x[1]:
                            data={m["name"]:m["size_bytes"] for m in x[1]}
                            assert data=={"A-model":1048576+7+7+4,"a-model":8,"b-model":5,".hidden":3,"Ω":9,"Ä":11,"bad-�":12},data
                            assert "outside-link" not in data and "regular-root" not in data
                    assert before==snapshot()
                print("PASS",path,expected_status,flush=True)
            paired(models)
            paired(str(models)+"/")
            paired(os.path.relpath(models,pathlib.Path.cwd()))
            paired(link)
            absent=root/"missing";paired(absent);assert not absent.exists()
            paired(models/"regular-root",500)
            # Bounds: genuine over-depth tree in synthetic root, C refuses
            # partial success. Rust's unbounded recursion can list it.
            deep=root/"deep";deep.mkdir();d=deep/"model";d.mkdir()
            for _ in range(66):d=d/"x";d.mkdir()
            (d/"data").write_text("fixture")
            seed(deep);before=snapshot()
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                assert read.call(instances[ri][2],prefix+P,headers)[0]==200
                assert read.call(instances[ci][2],prefix+P,headers)[0]==503
            assert before==snapshot()
            print("PASS explicit depth safety refusal",flush=True)
            seed(models);before=snapshot()
            for i,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                port=instances[i][2]
                with ThreadPoolExecutor(max_workers=2) as pool:
                    with async_test.locked("app_settings"):
                        first=pool.submit(read.call,port,prefix+P,headers)
                        async_test.wait_for(lambda:async_test.waiting("SELECT COALESCE((SELECT value_json FROM app_settings"))
                        second=pool.submit(read.call,port,prefix+P,headers)
                        import time
                        time.sleep(.2)
                        # The second FS job is admitted but waiting for the
                        # shared DB lane; a protected query to a different
                        # table can still use the spare standalone connection.
                        assert read.call(port,prefix+P,headers)[0]==503
                        blocked=fixture.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT COALESCE((SELECT value_json FROM app_settings%'")
                        assert blocked=="1",blocked
                        start=time.monotonic()
                        assert read.call(port,prefix+"/subtitle/knowledge/items?limit=1",headers)[0]==200
                        assert time.monotonic()-start<1.0
                        async_test.health(port)
                        assert first.result(timeout=8)[0]==500
                        assert second.result(timeout=8)[0]==500
                    assert read.call(port,prefix+P,headers)[0]==200
            for i in (0,2):assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            assert (outside/"bigfile").stat().st_size==500 and (a/"sparse.bin").stat().st_size==1024*1024
            assert (a/"file-link").is_symlink() and (a/"cycle").is_symlink() and (models/"outside-link").is_symlink()
            assert not absent.exists() and (d/"data").read_text()=="fixture"
            print("PASS both actual entries exact inventory/size/Unicode/path order, no writes, bounds, off-loop health and auth")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
