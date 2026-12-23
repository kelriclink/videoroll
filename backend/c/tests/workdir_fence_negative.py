#!/usr/bin/env python3
"""Actual Rust admission counterexample + C-only bounded dry run. No unlink."""
import os, tempfile, pathlib, subprocess, time, json
from uuid import uuid4
import source_recovery_differential as f
from workdir_maintenance_differential import create_task,job
CORE=f.C.parent/"vr_workdir_candidate_core_test"

def main():
    instances=[]; children=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-workdir-fence-") as temp:
            root=pathlib.Path(temp);work=root/"work";work.mkdir()
            original=f.env_for
            f.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_WORK_DIR=str(work),WORKDIR_RECENT_GRACE_SECONDS="900")
            rust=f.start(f.RUST,root,db);instances.append(rust)
            env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP="true",WORKDIR_RECENT_GRACE_SECONDS="900",VIDEOROLL_V2_WORK_DIR=str(work))
            old=time.time_ns()-3600*10**9
            def folder(base,kind,owner,old_dir=True):
                p=base/kind/owner;p.mkdir(parents=True);file=p/"data";file.write_bytes(b"abc")
                if old_dir:os.utime(file,ns=(old,old));os.utime(p,ns=(old,old))
                return p
            def held_stamp(task):
                p=folder(work,"youtube",task)
                proc=subprocess.Popen([str(CORE),str(work),str(p.relative_to(work))],env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
                children.append(proc);assert proc.stdout.readline().strip()=="200 1"
                assert json.loads(proc.stdout.readline())["entries"][0]["reclaimable"] is True
                return proc,p
            def check_rejected(proc,p):
                proc.stdin.write("go\n");proc.stdin.flush()
                assert proc.stdout.readline().split()[0]=="0"
                assert proc.wait(timeout=10)==0;children.remove(proc)
                assert (p/"data").read_bytes()==b"abc"
            def sql_lock(sql):
                proc=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-qAt","-v","ON_ERROR_STOP=1"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
                children.append(proc);proc.stdin.write("BEGIN; "+sql+"; SELECT 'locked';\n");proc.stdin.flush()
                while True:
                    line=proc.stdout.readline()
                    assert line!=""
                    if line.strip()=="locked":break
                return proc
            def unlock(proc):
                proc.stdin.write("ROLLBACK;\n\\q\n");proc.stdin.flush();proc.stdin.close()
                assert proc.wait(timeout=10)==0;children.remove(proc)
            task=str(uuid4())
            f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) VALUES('{task}','youtube','https://www.youtube.com/watch?v=ZZZZZZZZZZZ','own','created','rust')")
            proc,p=held_stamp(task)
            global_lock=sql_lock("SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))")
            try:
                code,body=f.request(rust[2],f"/api/v1/tasks/{task}/actions/youtube_download_enqueue","POST")
                assert code==200 and body=={"task_id":task,"status":"queued"},(code,body)
                assert f.sql(f"SELECT count(*) FROM vr2_workflows WHERE task_id='{task}' AND state='running'")=="1"
                # Admission succeeded while global claim lock and cleanup
                # lease were held. No worker ran; only queued rows committed.
                check_rejected(proc,p)
            finally:unlock(global_lock)
            print("PASS actual Rust enqueue commits despite held scheduler advisory + cleanup lease; fresh proof rejects",flush=True)
            task=create_task();proc,p=held_stamp(task)
            row_lock=sql_lock(f"SELECT id FROM tasks WHERE id='{task}' FOR UPDATE")
            try:
                f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) VALUES('{uuid4()}','youtube-download:{task}','processing',now()+interval '1 hour')")
                check_rejected(proc,p)
            finally:unlock(row_lock)
            print("PASS synthetic legacy NULL-task_id operation bypasses task row lock; fresh proof rejects",flush=True)
            # Separate private dry-run fixture, no touching first root.
            dry=root/"dry";dry.mkdir()
            env["VIDEOROLL_V2_WORK_DIR"]=str(dry)
            for i in range(54):folder(dry,"render",f"old-{i:03d}")
            folder(dry,"render","0\\unsafe")
            folder(dry,"youtube",create_task(),False)
            active=create_task();job("subtitle",active,"queued");folder(dry,"youtube",active)
            before_files=sorted(str(p.relative_to(dry)) for p in dry.rglob("data"))
            proc=subprocess.run([str(CORE),"dry-run"],env=env,text=True,capture_output=True,timeout=90,check=True)
            rows=proc.stdout.splitlines()
            assert rows[0]=="50 49 1 5",(rows[0],proc.stderr)
            a,b=map(json.loads,rows[1:])
            assert a==b and a["scanned_dirs"]==57 and a["reclaimable_dirs"]==55
            assert a["deleted_dirs"]==a["deleted_bytes"]==0 and a["deleted_paths"]==[]
            assert before_files==sorted(str(p.relative_to(dry)) for p in dry.rglob("data"))
            assert all((dry/p).read_bytes()==b"abc" for p in before_files)
            assert f.sql("SELECT value_json::text FROM app_settings WHERE key='orchestrator.workdir_maintenance'")=="{}"
            print("PASS dormant cap 50 (49 verified, 1 retained, 5 limited), exact before/after, 57 files retained",flush=True)
            deny=subprocess.run([str(CORE),"dry-run"],env=dict(env,VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP="false"),text=True,capture_output=True,timeout=10,check=True)
            assert deny.stdout.startswith("ERROR")
            f.sql("""UPDATE app_settings SET value_json=jsonb_build_object('lock_owner','other','lock_until',to_char(now()+interval '1 hour','YYYY-MM-DD"T"HH24:MI:SS')||'Z') WHERE key='orchestrator.workdir_maintenance'""")
            deny=subprocess.run([str(CORE),"dry-run"],env=env,text=True,capture_output=True,timeout=10,check=True)
            assert deny.stdout.startswith("ERROR")
            assert f.sql("SELECT value_json->>'lock_owner' FROM app_settings WHERE key='orchestrator.workdir_maintenance'")=="other"
            print("PASS disabled/live-owner dry-run gates",flush=True)
    finally:
        for p in children:
            if p.poll() is None:p.kill();p.wait()
        for i in instances:f.stop(i)
        subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
if __name__=="__main__":main()
