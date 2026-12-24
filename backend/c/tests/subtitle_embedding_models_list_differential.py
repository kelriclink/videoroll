#!/usr/bin/env python3
"""Actual original Rust/C POST model directory inventory with synthetic roots."""
import json,os,pathlib,subprocess,tempfile,time
from concurrent.futures import ThreadPoolExecutor
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
from subtitle_embedding_models_differential import seed,snapshot,SECRET
P="/subtitle/embedding/models/list"

def post(port,path,headers,body=b"{}",mime="application/json"):
    h=dict(headers)
    if mime is not None:h["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}{path}",method="POST",data=body,headers=h),timeout=15)
    except HTTPError as e:r=e
    with r:
        data=r.read()
        try:data=json.loads(data)
        except ValueError:data=data.decode("utf-8","replace")
        return r.status,r.headers.get("Content-Type","").split(";")[0],data

def main():
    instances=[]
    try:
        db=fixture.initialize()
        async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-embedding-models-list-") as temp:
            root=pathlib.Path(temp);configured=root/" configured ";configured.mkdir()
            override=root/" override ";override.mkdir()
            outside=root/"outside";outside.mkdir();(outside/"canary").write_bytes(b"x"*777)
            for base,names in ((configured,["Configured"]),(override,["A","a","Ω",".hidden","b-model"])):
                for i,name in enumerate(names):
                    d=base/name;d.mkdir();(d/"weights").write_bytes(b"x"*(i+3))
            (override/"A"/"nested").mkdir();(override/"A"/"nested"/"data").write_bytes(b"abcd")
            os.link(override/"A"/"weights",override/"A"/"hardlink")
            (override/"A"/"symlink").symlink_to(outside/"canary")
            (override/"A"/"cycle").symlink_to(override/"A")
            (override/"external").symlink_to(outside)
            (override/"regular").write_bytes(b"not a model")
            os.mkfifo(override/"b-model"/"fifo")
            bad=os.fsencode(override)+b"/bad-\xff";os.mkdir(bad)
            with open(bad+b"/data","wb") as f:f.write(b"bytes")
            alias=root/"root-link";alias.symlink_to(override)
            absent=root/"absent"
            seed(configured);before=snapshot()
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db));instances.append(read.service(binary,root,db))
            pairs=((0,2,"/api/v1",read.API),(1,3,"",read.HEADER))
            def compare(body,expected=None,mime="application/json",exact=True):
                for ri,ci,prefix,headers in pairs:
                    a=post(instances[ri][2],prefix+P,headers,body,mime)
                    b=post(instances[ci][2],prefix+P,headers,body,mime)
                    assert a[0]==b[0] and (expected is None or a[0]==expected),(body[:100],mime,a,b)
                    assert a[1]==b[1],(body[:100],mime,a,b)
                    if exact:assert a==b,(body[:100],mime,a,b)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    assert snapshot()==before
                return a
            cases=[({},200),({"model_dir":None},200),({"model_dir":""},200),({"model_dir":" 　"},200),({"model_dir":str(override)},200),
                ({"model_dir":str(override)+"/"},200),({"model_dir":os.path.relpath(override,pathlib.Path.cwd())},200),
                ({"model_dir":str(alias)},200),({"model_dir":str(absent)},200),
                ({"model_dir":str(override)+"\0ignored"},200),({"model_dir":str(override/"regular")},500),
                ({"unknown":{"nested":[1,2]},"model_dir":str(override)},200),([str(override)],200),([None],200)]
            for obj,status in cases:
                body=json.dumps(obj,ensure_ascii=False).encode()
                a=compare(body,status,exact=status!=500)
                if status==200 and obj in ({"model_dir":str(override)},):
                    assert {i["name"]:i["size_bytes"] for i in a[2]}=={"A":10,"a":4,"Ω":5,".hidden":6,"b-model":7,"bad-�":5},a
                if obj=={"model_dir":str(override)+"\0ignored"}:assert a[2]==[]
                print("PASS",str(obj)[:100],status,flush=True)
            # Errors differ in Serde parser location text; keep partial unless
            # exact Rust body contract is reproduced. Status and MIME agree.
            for body in (b"",b"{",b"null",b"1",b"true",b'""',b'{"model_dir":1}',b'{"model_dir":[]}',
                        b'{"model_dir":{}}',b'{"model_dir":false}',b'{"model_dir":null,"model_dir":null}',b'[]',b'[null,null]',b'[1,null]'):
                a=compare(body,exact=False)
                assert a[0] in (400,422),(body,a)
                print("PASS typed/syntax rejection",body,a[0],flush=True)
            # Typed IgnoredAny accepts out-of-range numbers in fields
            # that are not model_dir; this does not change selected paths.
            for body in (b'{"unknown":1e1000}',
                         b'{"unknown":{"a":[-1e1000,1e-99999]},"model_dir":null}',
                         b'{"model_dir\\u0000":1e1000,"model_dir":null}',
                         b'{"deep":' + b'['*200 + b'1e1000' + b']'*200 + b'}'):
                assert compare(body,200)==compare(b"{}",200)
            for body,status in ((b'{"model_dir":1e1000}',400),
                                (b'{"model_dir":1,"unknown":1e1000}',422),
                                (b'{"model_dir":null,"unknown":1e1000,"model_dir":null}',422),
                                (b'{"unknown":1e+}',400)):
                compare(body,status,exact=False)
            # Known literal errors preserve original serde/Axum line/column.
            for body,status in ((b"",400),(b" \n  ",400),(b"null",422),(b"\n true",422),
                                (b"false",422),(b"[]",422),(b"[null,null]",400),
                                (b'[ "x\\\"y",\n null]',400)):
                compare(body,status,exact=True)
            print("PASS typed ignored raw numbers and eight exact literal errors",flush=True)
            for mime in ("application/json; charset=utf-8","application/problem+json","APPLICATION/JSON"):
                compare(b"{}",200,mime)
            for mime in ("text/plain","application/json;broken","",None):
                compare(b"{}",415,mime,exact=False)
            deep=root/"deep";deep.mkdir();d=deep/"model";d.mkdir()
            for _ in range(66):d=d/"x";d.mkdir()
            (d/"data").write_bytes(b"fixture")
            for ri,ci,prefix,headers in pairs:
                body=json.dumps({"model_dir":str(deep)}).encode()
                assert post(instances[ri][2],prefix+P,headers,body)[0]==200
                assert post(instances[ci][2],prefix+P,headers,body)[0]==503
                # Auth is required before route reads filesystem.
                assert post(instances[ri][2],prefix+P,{},body)[0]==401
                assert post(instances[ci][2],prefix+P,{},body)[0]==401
            for i,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                port=instances[i][2];body=json.dumps({"model_dir":str(override)}).encode()
                with ThreadPoolExecutor(max_workers=2) as pool:
                    with async_test.locked("app_settings"):
                        first=pool.submit(post,port,prefix+P,headers,body)
                        async_test.wait_for(lambda:async_test.waiting("SELECT COALESCE((SELECT value_json FROM app_settings"))
                        second=pool.submit(post,port,prefix+P,headers,body)
                        time.sleep(.2)
                        assert post(port,prefix+P,headers,body)[0]==503
                        start=time.monotonic()
                        assert read.call(port,prefix+"/subtitle/knowledge/items?limit=1",headers)[0]==200
                        assert time.monotonic()-start<1.5
                        async_test.health(port)
                        assert first.result(timeout=8)[0]==500 and second.result(timeout=8)[0]==500
                    assert post(port,prefix+P,headers,body)[0]==200
            assert post(instances[3][2],P,{"x-videoroll-internal-token":"wrong"},b"{}")[0]==403
            assert snapshot()==before and not absent.exists()
            assert (outside/"canary").read_bytes()==b"x"*777 and (override/"A"/"symlink").is_symlink()
            print("PASS actual both entries model listing path/Unicode/size, auth/MIME/typed rejection, bounds, off-loop DB contention, no mutation",flush=True)
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
