"""Original Bilibili job receipt GET: real isolated Rust/C DB differential."""
import pathlib,subprocess,tempfile,uuid
import bilibili_settings_differential as b
import source_recovery_differential as f

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-bili-job-") as tmp:
        root=pathlib.Path(tmp);instances=[]
        try:
            for service in (False,True):
                for binary in (f.RUST,f.C):instances.append(b.start(binary,root,db,service))
            task=str(uuid.uuid4());ids=[uuid.uuid4() for _ in range(3)]
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','youtube','authorized','created','rust')")
            for i,(job,platform,aid,bvid,created,updated) in enumerate([
                (ids[0],"bilibili","'123'","'BV1TEST'","2026-12-23 13:21:45+08","2026-12-23 13:21:46.123+08"),
                (ids[1],"bilibili","NULL","NULL","2026-12-23 13:21:45.001234+08","2026-12-23 13:21:46.000001+08"),
                (ids[2],"douyin","NULL","'fixture-external'","2026-12-23 13:21:45.100+08","2026-12-23 13:21:46.12345+08")]):
                f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,aid,meta_json,created_at,updated_at) VALUES('{job}','{task}','{platform}','draft',{bvid},{aid},'{{}}'::jsonb,'{created}','{updated}')")
            for service in (False,True):
                ports=[p[2] for p in instances[(2 if service else 0):(4 if service else 2)]]
                token=b.HMAC if service else f.TOKEN
                base="/bilibili/publish/jobs/"
                for raw in [str(x) for x in ids]+[ids[0].hex,ids[0].urn,str(uuid.uuid4()),"not-a-uuid"]:
                    a,c=[b.req(p,path=base+raw,token=token,service=service) for p in ports]
                    assert a[0]==c[0],(raw,a,c)
                    if a[0]!=400:assert a==c,(raw,a,c)
                    if a[0]==200:assert set(a[1])=={"id","task_id","state","aid","bvid","created_at","updated_at"}
                for bad in (None,"bad"):
                    a,c=[b.req(p,path=base+str(ids[0]),token=bad,service=service) for p in ports]
                    assert a[0]==c[0] and a[0] in (401,403),(a,c)
                assert f.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}' AND state='draft'")=="3"
                print("PASS Bilibili receipt exact fields/timestamps, not found, UUID and auth",service,flush=True)
        finally:
            for instance in reversed(instances):f.stop(instance)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
