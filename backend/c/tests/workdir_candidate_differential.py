#!/usr/bin/env python3
"""Private temp directories + isolated PG; Rust GET oracle only, no deletion."""
import os, tempfile, pathlib, subprocess, time, json, shutil
from uuid import uuid4
import source_recovery_differential as f
from workdir_maintenance_differential import create_task, job, URL
from http_read_contract_differential import AUTH
import urllib.request

CORE=f.C.parent/"vr_workdir_candidate_core_test"
def main():
    instances=[]
    children=[]
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-candidate-proof-") as tmp:
            temp=pathlib.Path(tmp);root=temp/"work";root.mkdir()
            original=f.env_for
            f.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_WORK_DIR=str(root),WORKDIR_RECENT_GRACE_SECONDS="900")
            rust=f.start(f.RUST,temp,db);instances.append(rust)
            env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db,VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP="true",WORKDIR_RECENT_GRACE_SECONDS="900")
            old=time.time_ns()-3600*10**9
            def folder(kind,owner):
                p=root/kind/owner;p.mkdir(parents=True);file=p/"data";file.write_bytes(b"abc");os.utime(file,ns=(old,old));os.utime(p,ns=(old,old));return p
            def report(path):
                req=urllib.request.Request(f"http://127.0.0.1:{rust[2]}"+URL,headers=AUTH)
                with urllib.request.urlopen(req,timeout=10) as r:
                    rows=json.load(r)["entries"]
                return next(x for x in rows if x["rel_path"]==str(path.relative_to(root)))
            def prove(path,expect,change=lambda:None,action="go",oracle=True):
                rel=str(path.relative_to(root))
                p=subprocess.Popen([str(CORE),str(root),rel],env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
                children.append(p)
                assert p.stdout.readline().strip()=="200 1",rel
                initial=json.loads(p.stdout.readline())
                assert initial["entries"][0]["rel_path"]==rel and initial["entries"][0]["reclaimable"] is True
                if oracle:assert report(path)==initial["entries"][0],(rel,initial["entries"][0],report(path))
                change()
                if oracle:assert report(path)["reclaimable"]==expect,rel
                assert p.poll() is None
                p.stdin.write(action+"\n");p.stdin.flush()
                row=p.stdout.readline().strip().split()
                assert bool(int(row[0]))==expect,(rel,row,expect)
                assert p.wait(timeout=10)==0
                children.remove(p)
                assert path.exists() and (path/"data").exists(),rel
                print("PASS",rel,expect,flush=True)
            idle=create_task()
            p=folder("youtube",idle);prove(p,True)
            active=create_task();p=folder("youtube",active)
            prove(p,False,lambda:job("subtitle",active,"queued"))
            active=create_task();p=folder("youtube",active)
            prove(p,False,lambda:job("render",active,"running"))
            active=create_task();p=folder("youtube",active)
            prove(p,False,lambda:f.sql(f"INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration) VALUES('{uuid4()}','{active}','paused',1,'download','{{}}')"))
            active=create_task();p=folder("youtube",active)
            prove(p,False,lambda:f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) VALUES('{uuid4()}','youtube-download:{active}','processing',now()+interval '1 hour')"))
            idle=create_task();p=folder("subtitle",job("subtitle",idle,"succeeded"));prove(p,True)
            idle=create_task();s=job("subtitle",idle,"succeeded");p=folder("subtitle",s)
            prove(p,False,lambda:f.sql(f"UPDATE subtitle_jobs SET status='running' WHERE id='{s}'"))
            p=folder("render",job("render",None,"failed"));prove(p,True)
            initially_active=create_task();p=folder("youtube",initially_active);job("subtitle",initially_active,"queued")
            proc=subprocess.run([str(CORE),str(root),str(p.relative_to(root))],env=env,text=True,capture_output=True,timeout=10,check=True)
            assert proc.stdout.strip()=="200 0" and not report(p)["reclaimable"]
            print("PASS initial active row cannot produce identity stamp",flush=True)
            p=folder("render","old-cancel");prove(p,False,action="cancel",oracle=False)
            p=folder("render","different-valid-lease");prove(p,False,action="reacquire",oracle=False)
            p=folder("render","old-size");prove(p,False,lambda:(p/"data").write_bytes(b"longer"),oracle=False)
            p=folder("render","old-mtime");prove(p,False,lambda:os.utime(p/"data",ns=(old+17,old+17)),oracle=False)
            p=folder("render","old-inode")
            def replacement():
                p.rename(p.with_name("old-inode-stash"));folder("render","old-inode")
            prove(p,False,replacement,oracle=False)
            p=folder("render","same-size-same-mtime")
            def rewrite():
                (p/"data").write_bytes(b"xyz")
                os.utime(p/"data",ns=(old,old))
            prove(p,False,rewrite,oracle=False)
            p=folder("render","nested-replacement")
            nested=p/"nested";nested.mkdir();(nested/"child").write_bytes(b"x")
            os.utime(nested/"child",ns=(old,old));os.utime(nested,ns=(old,old));os.utime(p,ns=(old,old))
            def replace_nested():
                (nested/"child").rename(nested/"old-child")
                (nested/"child").write_bytes(b"x")
                os.utime(nested/"child",ns=(old,old));os.utime(nested,ns=(old,old))
            prove(p,False,replace_nested,oracle=False)
            p=folder("render","expired-lease")
            prove(p,False,lambda:f.sql("UPDATE app_settings SET value_json=jsonb_set(value_json,'{lock_until}','\"2000-01-01T00:00:00Z\"') WHERE key='orchestrator.workdir_maintenance'"),oracle=False)
            p=folder("render","changed-owner")
            prove(p,False,lambda:f.sql("UPDATE app_settings SET value_json=jsonb_set(value_json,'{lock_owner}','\"other-owner\"') WHERE key='orchestrator.workdir_maintenance'"),oracle=False)
            f.sql("UPDATE app_settings SET value_json='{}' WHERE key='orchestrator.workdir_maintenance'")
            outside=temp/"outside";outside.mkdir();(outside/"data").write_bytes(b"canary")
            link=root/"render"/"symlink";link.symlink_to(outside)
            for rel in ("render/symlink","render/../outside","unknown/x","render/","render/x/y","render/x\\y"):
                proc=subprocess.run([str(CORE),str(root),rel],env=env,text=True,capture_output=True,timeout=10,check=True)
                assert proc.stdout.strip()=="200 0",(rel,proc.stdout)
            linked=temp/"linked-root";linked.symlink_to(root)
            ancestor=temp/"linked-parent";ancestor.symlink_to(temp)
            for badroot in (str(linked),str(linked)+"/",str(ancestor/"work"),str(root)+"/"):
                proc=subprocess.run([str(CORE),badroot,"render/old-cancel"],env=env,text=True,capture_output=True,timeout=10,check=True)
                assert proc.stdout.strip()=="200 0",(badroot,proc.stdout)
            # Symlink leaf is metadata only, never opens target.
            leaf=folder("render","symlink-leaf");(leaf/"link").symlink_to(outside)
            os.utime(leaf,ns=(old,old));prove(leaf,True)
            origin=os.environ.get("VIDEOROLL_ORIGINAL_MOUNT_NS")
            if origin:
                assert os.readlink("/proc/self/ns/mnt")!=origin, "must be private mount namespace"
                # Confirm root mount propagation is not shared.
                root_mount=next(x for x in pathlib.Path("/proc/self/mountinfo").read_text().splitlines() if x.split()[4]=="/")
                assert not any(x.startswith("shared:") for x in root_mount.split(" - ")[0].split()[6:])
                mounted=set()
                def bind(source,dest):
                    subprocess.run(["mount","--bind",str(source),str(dest)],check=True,capture_output=True)
                    mounted.add(dest)
                def unbind(dest):
                    if dest in mounted:
                        subprocess.run(["umount",str(dest)],check=True,capture_output=True)
                        mounted.remove(dest)
                def reject_initial(path):
                    proc=subprocess.run([str(CORE),str(root),str(path.relative_to(root))],env=env,text=True,capture_output=True,timeout=10,check=True)
                    assert proc.stdout.strip()=="200 0",(path,proc.stdout)
                mount_point=folder("render","same-inode-bind")
                try:
                    bind(mount_point,mount_point)
                    reject_initial(mount_point)
                finally: unbind(mount_point)
                nested=folder("render","nested-bind")
                sub=nested/"sub";sub.mkdir();(sub/"child").write_bytes(b"nested")
                os.utime(sub,ns=(old,old));os.utime(nested,ns=(old,old))
                try:
                    bind(sub,sub)
                    reject_initial(nested)
                finally: unbind(sub)
                dest=folder("render","file-bind")
                try:
                    bind(dest/"data",dest/"data")
                    reject_initial(dest)
                finally:unbind(dest/"data")
                p=folder("render","candidate-mounted-after-report")
                try:prove(p,False,lambda:bind(p,p),oracle=False)
                finally:unbind(p)
                p=folder("render","root-mounted-after-report")
                try:prove(p,False,lambda:bind(root,root),oracle=False)
                finally:unbind(root)
                p=folder("render","parent-mounted-after-report")
                try:prove(p,False,lambda:bind(root/"render",root/"render"),oracle=False)
                finally:unbind(root/"render")
                p=folder("render","nested-mounted-after-report")
                sub=p/"sub";sub.mkdir();(sub/"child").write_bytes(b"nested");os.utime(sub/"child",ns=(old,old));os.utime(sub,ns=(old,old));os.utime(p,ns=(old,old))
                try:prove(p,False,lambda:bind(sub,sub),oracle=False)
                finally:unbind(sub)
                print("PASS 7 actual same-device same-inode bind mounts rejected before/after stamp in private mount namespace",flush=True)
            else:
                print("SKIP private mount namespace cases (set VIDEOROLL_ORIGINAL_MOUNT_NS and unshare --mount --propagation private)",flush=True)
            if shutil.which("strace"):
                for syscall in ("openat2","statx"):
                    proc=subprocess.run(["strace","-qq","-e",f"trace={syscall}","-e",f"inject={syscall}:error=ENOSYS",str(CORE),str(root),"render/old-cancel"],env=env,text=True,capture_output=True,timeout=10,check=True)
                    assert proc.stdout.strip()=="200 0" and "ENOSYS" in proc.stderr,(syscall,proc.stdout,proc.stderr)
                print("PASS actual syscall ENOSYS injection fails closed without fallback",flush=True)
            assert (outside/"data").read_bytes()==b"canary"
            print("PASS 10 invalid/symlink paths; outside canary unchanged; no deletion",flush=True)
    finally:
        for p in children:
            if p.poll() is None:p.kill();p.wait()
        for i in instances:f.stop(i)
        subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
if __name__=="__main__":main()
