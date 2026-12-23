#!/usr/bin/env python3
"""Existing immutable-log startup conflict update; actual guarded Rust oracle."""
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
import native_subtitle_reuse_differential as reuse
from native_subtitle_lease_differential import BINARY,claim,sql,setting,release,GUARD

PROFILE={"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]}
CFG=dict(reuse.CFG,native_subtitle_fixture_v1="startup")
def fixture(root):
    return reuse.fixture(root,config=CFG)
def start(db,x,token,gen=2):
    return subprocess.run([str(BINARY),"fixture-start",db,*x["ids"],token,str(gen),x["op"],str(x["root"])],
                          text=True,capture_output=True,timeout=40)
def mirror(x):
    return json.loads(sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{x['ids'][2]}'"))
def frozen(x):
    t,w,j=x["ids"]
    return reuse.exact(x)+sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]')::text FROM assets a WHERE task_id='{t}'")+sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]')::text FROM storage_objects o WHERE storage_key='{x['log']}'")
def captured(x):
    t,w,j=x["ids"]
    row=json.loads(sql(f"SELECT snapshot::text FROM fixture_start_capture WHERE job_id='{j}' ORDER BY serial LIMIT 1"))
    return reuse.normalize(x,row)
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-start-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD);subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",VIDEOROLL_V2_ASR_ENDPOINT="http://127.0.0.1:1/audio/transcriptions")
        setting("subtitle.auto_profile",PROFILE);setting("subtitle.asr",{});setting("subtitle.translate",{})
        setting("workflow.global_pause",{"paused":False})
        sql("""CREATE TABLE fixture_start_capture(serial bigserial,job_id uuid,snapshot jsonb);
        CREATE FUNCTION fixture_capture_start() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.status::text='running' AND (OLD.status::text<>'running' OR OLD.lease_owner IS DISTINCT FROM NEW.lease_owner) THEN
          INSERT INTO fixture_start_capture(job_id,snapshot)
          SELECT NEW.id,jsonb_build_object('status',NEW.status,'progress',NEW.progress,'request',NEW.request_json,
            'logs',NEW.logs_key,'error',NEW.error_message,'same_task',NEW.task_id=j.task_id,
            'same_operation',NEW.operation_key=j.operation_key,'same_token',NEW.lease_owner=j.lease_token::text,
            'same_lease',NEW.lease_until=j.lease_until,'heartbeat',NEW.heartbeat_at IS NOT NULL,
            'created_preserved',NEW.created_at=OLD.created_at,'updated',NEW.updated_at>=OLD.updated_at,
            'attempts',j.attempts,'native_state',j.state,'generation',j.generation,'result',j.result)
          FROM vr2_jobs j WHERE j.id=NEW.id;
        END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_capture_start AFTER UPDATE ON subtitle_jobs FOR EACH ROW EXECUTE FUNCTION fixture_capture_start()""")
        r,c=fixture(root),fixture(root)
        before_r=mirror(r);before_c=mirror(c)
        assert before_r["status"]==before_c["status"]=="queued"
        rr=reuse.rust_run(env,r)
        setting("workflow.global_pause",{"paused":False})
        token=claim(db,c["ids"])["lease_token"]
        p=start(db,c,token);assert p.returncode==0,p.stderr
        assert json.loads(p.stdout)=={"started":True}
        assert captured(c)==captured(r),(captured(c),captured(r))
        now=mirror(c)
        for key in ("created_at","progress","request_json","logs_key","operation_key","task_id"):
            assert now[key]==before_c[key],key
        assert now["status"]=="running" and now["lease_owner"]==token and now["error_message"] is None
        assert sql(f"SELECT state FROM vr2_jobs WHERE id='{c['ids'][2]}'")=="running"
        assert (root/c["log"]).read_bytes()==reuse.TEXT
        assert reuse.complete(db,c,token).returncode==0
        assert reuse.snap(c)==rr
        assert (root/r["log"]).read_bytes()==(root/c["log"]).read_bytes()==reuse.TEXT
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS guarded real Rust/C existing startup mirror captured before settlement, immutable log bytes + preserved request/progress/created and exact complete handoff",flush=True)

        for mode in ("wrong_marker","settings","no_mirror","wrong_op","raw_missing","raw_pin","log_missing","log_symlink",
                     "log_sha","log_duplicate","log_gc","wrong_token","expiry","owner","stopped","generation","flow","operation","task_state"):
            x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
            if mode=="wrong_marker":sql(f"UPDATE vr2_workflows SET configuration=configuration-'native_subtitle_fixture_v1' WHERE id='{w}'")
            elif mode=="settings":setting("subtitle.translate",{"default_enable_summary":True})
            elif mode=="no_mirror":sql(f"DELETE FROM subtitle_jobs WHERE id='{j}'")
            elif mode=="wrong_op":sql(f"UPDATE subtitle_jobs SET operation_key='wrong:{j}' WHERE id='{j}'")
            elif mode=="raw_missing":sql(f"DELETE FROM assets WHERE task_id='{t}' AND kind='video_raw'")
            elif mode=="raw_pin":sql(f"UPDATE subtitle_jobs SET request_json=jsonb_set(request_json,'{{input,key}}','\"changed\"') WHERE id='{j}'")
            elif mode=="log_missing":(root/x["log"]).unlink()
            elif mode=="log_symlink":
                (root/x["log"]).unlink();(root/x["log"]).symlink_to(root/x["key"])
            elif mode=="log_sha":(root/x["log"]).write_bytes(b"z"*len(reuse.TEXT))
            elif mode=="log_duplicate":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES(gen_random_uuid(),'{t}','log','{x['log']}','{reuse.SHA}',{len(reuse.TEXT)})")
            elif mode=="log_gc":sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{x['log']}','{reuse.SHA}',{len(reuse.TEXT)},'deleting',now())")
            elif mode=="wrong_token":token=str(uuid4())
            elif mode=="expiry":release(x["ids"])
            elif mode=="owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'")
            elif mode=="stopped":sql(f"UPDATE tasks SET stopped_status='downloaded' WHERE id='{t}'")
            elif mode=="generation":sql(f"UPDATE vr2_workflows SET generation=3 WHERE id='{w}'")
            elif mode=="flow":sql(f"UPDATE vr2_workflows SET state='canceled' WHERE id='{w}'")
            elif mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='changed:{j}' WHERE id='{j}'")
            elif mode=="task_state":sql(f"UPDATE tasks SET status='canceled' WHERE id='{t}'")
            before=frozen(x);p=start(db,x,token)
            assert p.returncode!=0 and frozen(x)==before,(mode,p.stderr)
            assert sql(f"SELECT count(*) FROM fixture_start_capture WHERE job_id='{j}'")=="0",mode
            if mode=="settings":setting("subtitle.translate",{})
            release(x["ids"])
        # Unchanged mirror row held across native expiry. Predicate may have
        # matched before lock wait; second active clock gate must reject.
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{j}'")
        before=frozen(x)
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write(f"BEGIN; SELECT id FROM subtitle_jobs WHERE id='{j}' FOR UPDATE; SELECT 'LOCKED';\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()==j and holder.stdout.readline().strip()=="LOCKED"
            pending=subprocess.Popen([str(BINARY),"fixture-start",db,*x["ids"],token,"2",x["op"],str(root)],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(30):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT s.id FROM subtitle_jobs s WHERE%')")=="t":break
                time.sleep(.1)
            else:raise AssertionError("mirror lock wait not observed")
            assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t"
            while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t":time.sleep(.15)
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush()
            assert holder.wait(timeout=10)==0
            out,err=pending.communicate(timeout=30)
            assert pending.returncode!=0 and frozen(x)==before,(out,err)
        finally:
            if pending and pending.poll() is None:pending.kill();pending.communicate()
            if holder.poll() is None:holder.kill();holder.communicate()
        release(x["ids"])
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        before=frozen(x)
        sql(f"""CREATE FUNCTION fixture_abort_start() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.id='{j}' THEN RAISE EXCEPTION 'fixture transactional start failure'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER zz_fixture_abort_start AFTER UPDATE ON subtitle_jobs FOR EACH ROW EXECUTE FUNCTION fixture_abort_start()""")
        try:
            p=start(db,x,token);assert p.returncode!=0 and frozen(x)==before
            assert sql(f"SELECT count(*) FROM fixture_start_capture WHERE job_id='{j}'")=="0"
        finally:sql("DROP TRIGGER zz_fixture_abort_start ON subtitle_jobs; DROP FUNCTION fixture_abort_start()")
        assert start(db,x,token).returncode==0
        release(x["ids"])
        # Same-size log replacement while the UPDATE trigger is running:
        # post-write proof must roll back the mirror, not overwrite bytes.
        x=fixture(root);t,w,j=x["ids"];token=claim(db,x["ids"])["lease_token"]
        before=frozen(x);pending=None
        sql(f"""CREATE FUNCTION fixture_wait_start() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.id='{j}' THEN PERFORM pg_sleep(3); END IF; RETURN NEW; END $$;
        CREATE TRIGGER zz_fixture_wait_start AFTER UPDATE ON subtitle_jobs FOR EACH ROW EXECUTE FUNCTION fixture_wait_start()""")
        try:
            pending=subprocess.Popen([str(BINARY),"fixture-start",db,*x["ids"],token,"2",x["op"],str(root)],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(30):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE 'UPDATE subtitle_jobs s SET status=%')")=="t":break
                time.sleep(.1)
            else:raise AssertionError("startup update wait not observed")
            changed=b"z"*len(reuse.TEXT);(root/x["log"]).write_bytes(changed)
            out,err=pending.communicate(timeout=30)
            assert pending.returncode!=0 and frozen(x)==before,(out,err)
            assert (root/x["log"]).read_bytes()==changed
            assert sql(f"SELECT count(*) FROM fixture_start_capture WHERE job_id='{j}'")=="0"
        finally:
            if pending and pending.poll() is None:pending.kill();pending.communicate()
            sql("DROP TRIGGER zz_fixture_wait_start ON subtitle_jobs; DROP FUNCTION fixture_wait_start()")
        release(x["ids"])
        print("PASS fixture config/source/immutable log/owner/gen/operation/refusal, actual mirror row wait expiry, changed log and rollback",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
