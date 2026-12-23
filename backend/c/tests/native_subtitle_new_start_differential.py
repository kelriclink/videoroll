#!/usr/bin/env python3
"""Fixed synthetic new mirror insert, exact guarded Rust startup request."""
import json
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
import native_subtitle_reuse_differential as reuse
import native_subtitle_start_differential as old
from native_subtitle_lease_differential import BINARY,claim,sql,setting,release,GUARD

CFG=dict(reuse.CFG,native_subtitle_fixture_v1="startup_new")
MODEL="synthetic-subtitle-start-v1"
ENDPOINT="http://127.0.0.1:1/audio/transcriptions"
def fixture(root):
    x=reuse.fixture(root,config=CFG)
    sql(f"DELETE FROM subtitle_jobs WHERE id='{x['ids'][2]}'")
    return x
def env_for(root,db):
    return dict(f.env_for(root,db),VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",
                VIDEOROLL_V2_ASR_ENDPOINT=ENDPOINT,VIDEOROLL_V2_ASR_MODEL=MODEL)
def start(db,x,token,*,env=None,gen=2):
    return subprocess.run([str(BINARY),"fixture-start-new",db,*x["ids"],token,str(gen),x["op"],str(x["root"])],
                          env=env if env is not None else env_for(x["root"],db),text=True,capture_output=True,timeout=40)
def capture(x):
    row=json.loads(sql(f"SELECT snapshot::text FROM fixture_new_start_capture WHERE job_id='{x['ids'][2]}' ORDER BY serial LIMIT 1"))
    return reuse.normalize(x,row)
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-start-new-",dir="/tmp") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD);subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog))
        setting("subtitle.auto_profile",old.PROFILE);setting("subtitle.asr",{});setting("subtitle.translate",{})
        setting("workflow.global_pause",{"paused":False})
        sql("""CREATE TABLE fixture_new_start_capture(serial bigserial,job_id uuid,snapshot jsonb);
        CREATE FUNCTION fixture_capture_new_start() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.status::text='running' THEN
          INSERT INTO fixture_new_start_capture(job_id,snapshot)
          SELECT NEW.id,jsonb_build_object('status',NEW.status,'progress',NEW.progress,'request',NEW.request_json,
            'logs',NEW.logs_key,'error',NEW.error_message,'same_task',NEW.task_id=j.task_id,
            'same_operation',NEW.operation_key=j.operation_key,'same_token',NEW.lease_owner=j.lease_token::text,
            'same_lease',NEW.lease_until=j.lease_until,'heartbeat',NEW.heartbeat_at IS NOT NULL,
            'created_exact',NEW.created_at=j.created_at,'updated',NEW.updated_at>=NEW.created_at,
            'attempts',j.attempts,'native_state',j.state,'generation',j.generation,'result',j.result)
          FROM vr2_jobs j WHERE j.id=NEW.id;
          END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_capture_new_start AFTER INSERT ON subtitle_jobs FOR EACH ROW EXECUTE FUNCTION fixture_capture_new_start()""")
        r,c=fixture(root),fixture(root)
        rr=reuse.rust_run(env,r)
        setting("workflow.global_pause",{"paused":False})
        token=claim(db,c["ids"])["lease_token"]
        # Same authorized disposable DB, malformed DSN options/root or
        # missing synthetic environment must be refused before libpq. Use
        # only the local fixture address in negatives, no external probes.
        before=old.frozen(c)
        bad_root=root/"child";bad_root.mkdir()
        # LD_PRELOAD guard logs every successful/denied connection from the
        # test binary. All preflight negatives must leave its log absent.
        rejection_log=root/"reject-connect.log"
        re=dict(env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(rejection_log))
        def reject(p):
            assert p.returncode==2 and "fixture connection/root marker" in p.stderr,p.stderr
            assert old.frozen(c)==before
            assert not rejection_log.exists() or not rejection_log.read_bytes()
        for result in (start(db+"?connect_timeout=1",c,token,env=re),
                       start(db,dict(c,root=bad_root),token,env=re),
                       start(db,c,token,env=dict(re,PGHOSTADDR="127.0.0.1")),
                       start(db,c,token,env=dict(re,PGAPPNAME="fixture-reject")),
                       start(db,c,token,env={k:v for k,v in re.items() if k!="VIDEOROLL_V2_ASR_MODEL"})):
            reject(result)
        symlink=root.with_name(root.name+"_link")
        symlink.symlink_to(root,target_is_directory=True)
        try:reject(start(db,dict(c,root=symlink),token,env=re))
        finally:symlink.unlink()
        root.chmod(0o755)
        try:reject(start(db,c,token,env=re))
        finally:root.chmod(0o700)
        p=start(db,c,token,env=re);assert p.returncode==0,p.stderr
        assert "allow-pg" in rejection_log.read_text() and "deny-" not in rejection_log.read_text()
        a,b=capture(r),capture(c)
        assert a==b,(a,b)
        assert a["status"]=="running" and a["progress"]==0 and a["created_exact"] and a["same_lease"]
        assert a["request"]["asr"]=={"engine":"auto","language":"auto","model":MODEL}
        assert sql(f"SELECT state FROM vr2_jobs WHERE id='{c['ids'][2]}'")=="running"
        assert (root/c["log"]).read_bytes()==reuse.TEXT
        before=old.frozen(c)
        assert start(db,c,token).returncode!=0 and old.frozen(c)==before
        p=reuse.complete(db,c,token);assert p.returncode==0,p.stderr
        assert reuse.snap(c)==rr
        assert (root/r["log"]).read_bytes()==(root/c["log"]).read_bytes()==reuse.TEXT
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS guarded actual Rust/C new mirror INSERT exact full request/defaults/created_at/lease, historical completion and immutable log",flush=True)
        for mode in ("no_env","model","endpoint","marker","settings","raw_absent","raw_changed","log_missing","log_bad","log_gc",
                     "foreign_mirror","token","generation","stopped","flow","operation","expiry"):
            x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"];ce=env_for(root,db)
            if mode=="no_env":ce=f.env_for(root,db)
            elif mode=="model":ce["VIDEOROLL_V2_ASR_MODEL"]="other-model"
            elif mode=="endpoint":ce["VIDEOROLL_V2_ASR_ENDPOINT"]="http://127.0.0.1:2/audio/transcriptions"
            elif mode=="marker":sql(f"UPDATE vr2_workflows SET configuration=configuration-'native_subtitle_fixture_v1' WHERE id='{w}'")
            elif mode=="settings":setting("subtitle.asr",{"default_engine":"external-whisper"})
            elif mode=="raw_absent":sql(f"DELETE FROM assets WHERE task_id='{t}' AND kind='video_raw'")
            elif mode=="raw_changed":sql(f"UPDATE assets SET storage_key='fixture-other-raw' WHERE task_id='{t}' AND kind='video_raw'")
            elif mode=="log_missing":(root/x["log"]).unlink()
            elif mode=="log_bad":(root/x["log"]).write_bytes(b"z"*len(reuse.TEXT))
            elif mode=="log_gc":sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{x['log']}','{reuse.SHA}',{len(reuse.TEXT)},'deleting',now())")
            elif mode=="foreign_mirror":
                other=fixture(root)["ids"][0]
                sql(f"INSERT INTO subtitle_jobs(id,task_id,operation_key,status,request_json) VALUES('{j}','{other}','other:{j}','queued','{{\"keep\":true}}')")
            elif mode=="token":token=str(uuid4())
            elif mode=="generation":sql(f"UPDATE vr2_workflows SET generation=3 WHERE id='{w}'")
            elif mode=="stopped":sql(f"UPDATE tasks SET stopped_status='downloaded' WHERE id='{t}'")
            elif mode=="flow":sql(f"UPDATE vr2_workflows SET state='canceled' WHERE id='{w}'")
            elif mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='changed:{j}' WHERE id='{j}'")
            elif mode=="expiry":release(x["ids"])
            before=old.frozen(x);m=sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{j}'")
            p=start(db,x,token,env=ce)
            assert p.returncode!=0 and old.frozen(x)==before,(mode,p.stderr)
            assert sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{j}'")==m
            if mode=="settings":setting("subtitle.asr",{})
            release(x["ids"])
        # Four identical same-held-token new inserts: exactly one actual row
        # and one capture; subsequent attempts refuse, no conflict UPDATE.
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        with ThreadPoolExecutor(max_workers=4) as pool:ps=list(pool.map(lambda _:start(db,x,token),range(4)))
        assert sum(p.returncode==0 for p in ps)==1
        assert sql(f"SELECT count(*) FROM fixture_new_start_capture WHERE job_id='{j}'")=="1"
        assert old.mirror(x)["request_json"]["asr"]["model"]==MODEL
        release(x["ids"])
        # If latest raw row blocks until native lease expiry, no mirror insert.
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{j}'")
        before=old.frozen(x)
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write(f"BEGIN; SELECT storage_key FROM assets WHERE task_id='{t}' AND kind='video_raw' FOR UPDATE; SELECT 'LOCKED';\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()==x["raw"] and holder.stdout.readline().strip()=="LOCKED"
            pending=subprocess.Popen([str(BINARY),"fixture-start-new",db,*x["ids"],token,"2",x["op"],str(root)],
                                     env=env_for(root,db),stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(30):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT (SELECT storage_key FROM assets a WHERE%')")=="t":break
                time.sleep(.1)
            else:raise AssertionError("raw asset lock wait not observed")
            assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t"
            while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t":time.sleep(.15)
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush()
            assert holder.wait(timeout=10)==0
            out,err=pending.communicate(timeout=30)
            assert pending.returncode!=0 and old.frozen(x)==before,(out,err)
        finally:
            if pending and pending.poll() is None:pending.kill();pending.communicate()
            if holder.poll() is None:holder.kill();holder.communicate()
        release(x["ids"])
        # Transaction-level failure after INSERT rolls back both mirror and capture.
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        before=old.frozen(x)
        sql(f"""CREATE FUNCTION fixture_abort_new_start() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.id='{j}' THEN RAISE EXCEPTION 'fixture transactional new startup failure'; END IF; RETURN NEW; END $$;
        CREATE CONSTRAINT TRIGGER fixture_abort_new_start AFTER INSERT ON subtitle_jobs DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION fixture_abort_new_start()""")
        try:
            p=start(db,x,token);assert p.returncode!=0 and old.frozen(x)==before,p.stderr
            assert sql(f"SELECT count(*) FROM fixture_new_start_capture WHERE job_id='{j}'")=="0"
        finally:sql("DROP TRIGGER fixture_abort_new_start ON subtitle_jobs; DROP FUNCTION fixture_abort_new_start()")
        assert start(db,x,token).returncode==0
        release(x["ids"])
        print("PASS synthetic env/config/raw/log/conflicting mirror/gen/lease/owner refusal, four-way one insert, post-lock expiry, deferred rollback/recovery",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
