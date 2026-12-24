#!/usr/bin/env python3
"""Actual scoped manual-enqueued local raw reuse; no media transport.

Only synthetic bytes, a fake ffprobe and a private no-network PG container.
Successful and exhausted probe cases are paired with the real Rust worker.
Narrow C scope holds (no eligible proof, topology, flags) are not parity claims.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as f
from render_management_canonical_read_differential import PrivatePG, binary_fence

BYTES=b"synthetic-local-raw-fixture-only"
SHA=hashlib.sha256(BYTES).hexdigest()
URL="https://youtu.be/0123456789A"
CFG=dict(manual_download_only=True,manual_download_enqueued=True,
         auto_publish=False,auto_dub_p2=False,legacy_auto_runtime_profile=False,
         auto_publish_platforms=[])
PROBE="""#!/usr/bin/python3
import json,os,pathlib,sys,time
expected=pathlib.Path(os.environ['FIXTURE_FILE'])
arg=sys.argv[-1]
if arg=='/proc/self/fd/0':
    assert sys.argv[1:-1]==['-v','error','-protocol_whitelist','file','-format_whitelist','mov,mp4,m4a,3gp,3g2,mj2,matroska,webm','-show_entries','format=duration:stream=codec_type','-of','json']
    file=pathlib.Path(arg)
else:
    assert pathlib.Path(arg)==expected
    assert sys.argv[1:-1]==['-v','error','-show_entries','format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate','-of','json']
    file=expected
assert file.read_bytes()==b'synthetic-local-raw-fixture-only'
pathlib.Path(os.environ['PROBE_MARKER']).touch()
if os.environ['PROBE_MODE']=='fail':
    sys.exit(2)
if os.environ['PROBE_MODE']=='hold':
    time.sleep(8)
print(json.dumps({'format':{'duration':'1.25'},'streams':[{'codec_type':'video'}]}))
"""

def sql(q):return f.sql(q)

def seed(root, *, cfg=None, source="youtube", owner="rust", absent=False, wrong=False,
         state="pending", attempts=0, generation=1, job_generation=1, legacy=False):
    t,w,j,a=map(str,(uuid4(),uuid4(),uuid4(),uuid4()))
    key=f"{'raw' if legacy else 'v2/raw'}/{t}/source.mp4"
    path=root/key
    if not absent:
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(BYTES)
    sql(f"""INSERT INTO tasks(id,source_type,source_license,source_url,status,runtime_owner)
      VALUES('{t}',{f.literal(source)},'authorized','{URL}','created',{f.literal(owner)});
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
      VALUES('{w}','{t}',{generation},'running','download',{f.literal(json.dumps(CFG if cfg is None else cfg))}::jsonb);
      INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,status,
        request_json,max_attempts,attempt_count,lease_token,lease_until,runtime_engine,available_at)
      VALUES('{j}','{w}','{t}','download',{job_generation},'vr2:{w}:download:{job_generation}',
        '{state}','{{}}',4,{attempts},{'gen_random_uuid()' if state=='running' else 'NULL'},
        {"now()-interval '1 second'" if state=='running' else 'NULL'},'rust-v2',now());
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
      VALUES('{a}','{t}','video_raw','{key}','{'0'*64 if wrong else SHA}',{len(BYTES)})""")
    return t,w,j,a,key

def projection(e):
    t,w,j,a,key=e
    r=json.loads(sql(f"""SELECT jsonb_build_object(
       'task',(SELECT jsonb_build_array(status,error_code,error_message,download_stage_bytes,
           download_stage_total_bytes,download_stage_percent) FROM tasks WHERE id='{t}'),
       'flow',(SELECT jsonb_build_array(state,current_stage,last_error) FROM vr2_workflows WHERE id='{w}'),
       'job',(SELECT jsonb_build_object('state',state,'attempts',attempts,'result',result,
         'lease_cleared',lease_token IS NULL AND lease_until IS NULL,'finished',finished_at IS NOT NULL,
         'error',last_error) FROM vr2_jobs WHERE id='{j}'),
       'other_jobs',(SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND id<>'{j}'),
       'asset',(SELECT jsonb_build_array(storage_key,sha256,size_bytes,duration_ms) FROM assets WHERE id='{a}'),
       'asset_count',(SELECT count(*) FROM assets WHERE task_id='{t}'),
       'object',(SELECT jsonb_build_object('state',state,'sha',checksum_sha256,'size',size_bytes,
         'pinned',retain_until>now()+interval '47 hours') FROM storage_objects WHERE storage_key='{key}'),
       'refs',(SELECT count(*) FROM storage_object_refs WHERE owner_id='{w}' AND role='video_raw' AND storage_key='{key}'),
       'claims',(SELECT COALESCE(jsonb_agg(jsonb_build_object('stage',details->'stage','attempts',details->'attempts',
         'previous_state',details->'previous_state','had_previous_lease',details->'previous_lease_until'<>'null'::jsonb,
         'has_token',length(details->>'lease_token')=36,'has_host',length(details->>'host')>0,
         'has_boot_id',length(details->>'boot_id')=36) ORDER BY created_at),'[]'::jsonb)
         FROM workflow_events WHERE job_id='{j}' AND kind='job.claimed'),
       'outcomes',(SELECT COALESCE(jsonb_agg(jsonb_build_array(kind,details) ORDER BY kind),'[]'::jsonb)
         FROM workflow_events WHERE job_id='{j}' AND kind<>'job.claimed'))"""))
    return json.loads(json.dumps(r).replace(t,"TASK").replace(w,"FLOW"))

def run(root,db,e,backend="c",mode="ok",probe_count=1,extra=None,expected_rc=0):
    t,w,_,_,key=e
    binary=(f.C if backend=="c" else f.RUST).resolve(strict=True)
    args=[str(binary),"download-manual-enqueued-reuse",t,w] if backend=="c" else [
        str(binary),"trial-worker","--task",t,"--workflow",w]
    marker=root/(t+".probe")
    traced=root/(str(uuid4())+".trace")
    probe=root/"fake-ffprobe"
    env=dict(f.env_for(root,db),VIDEOROLL_V2_FFPROBE=str(probe),
             VIDEOROLL_V2_YT_DLP=str(root/"FORBIDDEN-DOWNLOADER"),
             FIXTURE_FILE=str(root/key),PROBE_MARKER=str(marker),PROBE_MODE=mode)
    env.update(extra or {})
    proc=subprocess.Popen(["strace","-f","-qq","-s","1024","-e","trace=execve,execveat,connect",
        "-o",str(traced),*args],env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,start_new_session=True)
    try:
        out,err=proc.communicate(timeout=45)
        assert proc.returncode==expected_rc,(backend,proc.returncode,out[-1000:],err[-1000:])
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid,signal.SIGKILL)
            proc.communicate(timeout=15)
    lines=traced.read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    def invocation(path,argv):return f'execve({json.dumps(str(path))}, {json.dumps(argv)},'
    assert len(execs)==1+probe_count and invocation(binary,args) in execs[0] and "= 0" in execs[0],execs
    if probe_count:
        if backend=="c":
            argv=[str(probe),"-v","error","-protocol_whitelist","file","-format_whitelist",
                  "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm","-show_entries",
                  "format=duration:stream=codec_type","-of","json","/proc/self/fd/0"]
        else:
            argv=[str(probe),"-v","error","-show_entries","format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate",
                  "-of","json",str(root/key)]
        assert invocation(probe,argv) in execs[1] and "= 0" in execs[1],execs
    conns=[l for l in lines if "connect(" in l]
    pg='sun_path='+json.dumps(str(root/"pg"/".s.PGSQL.5432"))
    permissible=[l for l in conns if ("AF_UNIX" in l and pg in l) or
                   ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l)]
    assert any(pg in l for l in conns) and conns==permissible
    return out

def check_netns():
    assert not any("proxy" in k.lower() or k.startswith("DOCKER_") for k in os.environ)
    links=json.loads(subprocess.check_output(["ip","-json","link","show"],text=True))
    assert len(links)==1 and links[0]["ifname"]=="lo" and "UP" in links[0]["flags"]
    for family in ("-4","-6"):
        assert json.loads(subprocess.check_output(["ip","-json",family,"route","show"],text=True))==[]
    a,b=os.stat("/proc/self/ns/net"),os.stat("/proc/1/ns/net")
    assert (a.st_dev,a.st_ino)!=(b.st_dev,b.st_ino)

def main():
    if not __debug__:
        raise RuntimeError("fixture requires assertions enabled")
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    check_netns();binary_fence()
    with tempfile.TemporaryDirectory(prefix="vr-manual-enqueued-reuse-") as tmp:
        root=Path(tmp);pg=PrivatePG(root)
        try:
            db=pg.init();f.sql=pg.sql
            probe=root/"fake-ffprobe";probe.write_text(PROBE);probe.chmod(0o700)
            for case,opts in (("native",{}),("legacy",{"legacy":True}),
                              ("expired",{"state":"running","attempts":1})):
                pairs=[]
                for backend in ("rust","c"):
                    e=seed(root,**opts);run(root,db,e,backend)
                    result=projection(e);assert result["flow"][:2]==["succeeded","download"]
                    assert result["job"]["state"]=="succeeded" and result["other_jobs"]==0
                    assert result["asset"][3]==1250 and result["asset_count"]==1
                    assert (root/e[-1]).read_bytes()==BYTES
                    pairs.append(result)
                assert pairs[0]==pairs[1],(case,pairs)
                print("PASS paired manual enqueued existing raw",case,flush=True)
            pairs=[]
            for backend in ("rust","c"):
                e=seed(root,attempts=3);run(root,db,e,backend,mode="fail",expected_rc=1 if backend=="rust" else 0)
                result=projection(e);assert result["job"]["state"]=="failed" and result["job"]["attempts"]==4
                assert result["other_jobs"]==0 and result["asset"][3] is None
                pairs.append(result)
            assert pairs[0]==pairs[1],pairs
            print("PASS paired exhausted failed probe",flush=True)
            holds=[
              (dict(cfg=dict(CFG,manual_download_enqueued=False)),{}),
              (dict(cfg=dict(CFG,manual_download_only=False)),{}),
              (dict(cfg=dict(CFG,manual_download_enqueued="true")),{}),
              (dict(cfg=dict(CFG,source_recovery={})),{}),
              (dict(owner="python"),{}),(dict(source="local"),{}),
              (dict(absent=True),{}),(dict(wrong=True),{}),
              (dict(generation=2),{}),
              ({},{"VIDEOROLL_V2_REMOTE_RENDER":"true"}),
              ({},{"VIDEOROLL_V2_DUBBING_BACKEND":"index-echo"})]
            for opts,extra in holds:
                e=seed(root,**opts);before=projection(e)
                run(root,db,e,probe_count=0,extra=extra)
                assert projection(e)==before and not before["claims"]
                sql(f"UPDATE vr2_workflows SET state='failed' WHERE id='{e[1]}'")
            print("PASS",len(holds),"C conservative scope holds; no claims or probes",flush=True)
            e=seed(root);before=projection(e)
            sql("""INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{"paused":true}')
              ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")
            run(root,db,e,probe_count=0);assert projection(e)==before
            sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            run(root,db,e,probe_count=1);assert projection(e)["job"]["state"]=="succeeded"
            print("PASS initial pause and resumed claim",flush=True)
            e=seed(root)
            # Mutate the exact registered proof inside the claim transaction.
            # C must neither probe nor settle success after proof drift.
            sql(f"""CREATE FUNCTION manual_drift() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.job_id='{e[2]}' AND NEW.kind='job.claimed' THEN
            UPDATE assets SET sha256=repeat('0',64) WHERE id='{e[3]}'; END IF; RETURN NEW; END $$;
            CREATE TRIGGER manual_drift AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION manual_drift()""")
            run(root,db,e,probe_count=0);r=projection(e)
            assert r["job"]["state"]=="pending" and r["job"]["attempts"]==1 and r["other_jobs"]==0
            assert len(r["claims"])==1 and r["asset"][3] is None
            sql("DROP TRIGGER manual_drift ON workflow_events; DROP FUNCTION manual_drift()")
            print("PASS proof drift fails owned claim without probe/success",flush=True)
            e=seed(root)
            # Simultaneous C candidates with one owned lease. Output inspection
            # has exact per-process trace; only winner may execute the probe.
            # Use an active lease hold independently as deterministic contention.
            sql(f"UPDATE operation_inbox SET status='running',attempt_count=1,lease_token=gen_random_uuid(),lease_until=now()+interval '60 seconds' WHERE id='{e[2]}'")
            before=projection(e)
            with ThreadPoolExecutor(max_workers=2) as pool:
                list(pool.map(lambda _:run(root,db,e,probe_count=0),range(2)))
            assert projection(e)==before
            sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id='{e[2]}'")
            run(root,db,e);assert projection(e)["job"]["attempts"]==2
            print("PASS concurrent active lease exclusion and expired reclaim",flush=True)
        finally:
            try:pg.cleanup()
            finally:binary_fence()

if __name__=="__main__":main()
