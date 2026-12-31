#!/usr/bin/env python3
"""Reversible exhausted-stage DB maintenance: real paused Rust global worker vs C."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse

import source_recovery_differential as f
from download_ordinary_claim_differential import BINARY,seed,sql
from download_ordinary_next_differential import setting
from download_ordinary_reuse_differential import wait,stop

# Only actual fixture Rust process receives this preload. No production
# credentials/config, no external TCP/DNS/UDP, no child process launches.
GUARD=r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
static void mark(const char *s,size_t n){
    const char *path=getenv("GUARD_LOG");
    if(path){int fd=(int)syscall(SYS_openat,AT_FDCWD,path,O_WRONLY|O_CREAT|O_APPEND,0600);
        if(fd>=0){(void)syscall(SYS_write,fd,s,n);(void)syscall(SYS_close,fd);}}
}
int socket(int domain,int type,int protocol){
    if((domain==AF_INET||domain==AF_INET6||domain==AF_UNIX) &&
       (type&~(SOCK_CLOEXEC|SOCK_NONBLOCK))==SOCK_STREAM)
        return (int)syscall(SYS_socket,domain,type,protocol);
    mark("deny-socket\n",12);errno=EACCES;return -1;
}
int connect(int fd,const struct sockaddr *a,socklen_t n){
    const char *port=getenv("GUARD_PG_PORT");
    if(a&&a->sa_family==AF_INET&&n>=sizeof(struct sockaddr_in)){
        const struct sockaddr_in *ip=(const struct sockaddr_in*)a;
        if(port&&ip->sin_addr.s_addr==htonl(INADDR_LOOPBACK)&&ntohs(ip->sin_port)==atoi(port)){
            mark("allow-pg\n",9);return (int)syscall(SYS_connect,fd,a,n);
        }
    }
    if(a&&a->sa_family==AF_UNIX)mark("deny-unix\n",10);
    else mark("deny-external\n",14);
    errno=EACCES;return -1;
}
int posix_spawnp(pid_t *p,const char *f,const posix_spawn_file_actions_t *a,const posix_spawnattr_t *b,char *const v[],char *const e[]){
    (void)p;(void)f;(void)a;(void)b;(void)v;(void)e;mark("deny-spawn\n",11);return EACCES;
}
int posix_spawn(pid_t *p,const char *f,const posix_spawn_file_actions_t *a,const posix_spawnattr_t *b,char *const v[],char *const e[]){
    (void)p;(void)f;(void)a;(void)b;(void)v;(void)e;mark("deny-spawn\n",11);return EACCES;
}
int execve(const char *p,char *const a[],char *const e[]){(void)p;(void)a;(void)e;mark("deny-exec\n",10);errno=EACCES;return -1;}
int execvp(const char *p,char *const a[]){(void)p;(void)a;mark("deny-exec\n",10);errno=EACCES;return -1;}
pid_t fork(void){mark("deny-fork\n",10);errno=EACCES;return -1;}
pid_t vfork(void){mark("deny-fork\n",10);errno=EACCES;return -1;}
"""

FAILURE="stage attempt budget exhausted after worker lease expiry"

def fixture():
    expired="now()-interval '1 minute'"
    live="now()+interval '10 minutes'"
    cases={}
    def add(label,eligible,**kwargs):
        entry=seed(source="local",**kwargs)
        cases[label]=(entry,eligible)
        return entry
    add("download-expired",True,state="running",attempts=2,max_attempts=2,until=expired)
    add("download-null-lease",True,state="running",attempts=1,until="NULL")
    add("pending-final",True,state="pending",attempts=1,available="now()+interval '1 hour'")
    for label,matching in (("subtitle-mirror",True),("subtitle-unrelated",False)):
        t,w,j=add(label,matching,state="running",attempts=1,until=expired,stage="subtitle",workflow_stage="subtitle")
        op=f"ordinary-test:{j}" if matching else "unrelated"
        token=sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{j}'")
        sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)"
            f" VALUES('{j}','{t}','running','{op}','{token}',now()-interval '1 minute',now())")
    add("render",True,state="running",attempts=1,until=expired,stage="render",workflow_stage="render")
    add("cleanup-published",True,state="running",attempts=1,until=expired,stage="cleanup",workflow_stage="cleanup",task_state="published")
    for name in ("parallel_echo","parallel_youdub"):
        add(name,True,state="running",attempts=1,until=expired,stage="dubbing",workflow_stage="render",cfg={name:True})
    add("live-last",False,state="running",attempts=1,until=live)
    add("expired-retryable",False,state="running",attempts=1,max_attempts=2,until=expired)
    add("paused-final",False,state="pending",attempts=1,workflow_state="paused")
    add("stale-generation",False,state="running",attempts=1,until=expired,workflow_generation=2)
    add("canceled-task",False,state="running",attempts=1,until=expired,task_state="canceled")
    add("python-owner",False,state="pending",attempts=1,owner="python")
    add("wrong-stage",False,state="pending",attempts=1,stage="dubbing",workflow_stage="render")
    add("awaiting-stage",False,state="awaiting",attempts=1)
    # Existing global quarantine only handles expired running/old awaiting
    # publishes; pending synthetic publish is untouched by both.
    add("publish-never-exhaust",False,state="pending",attempts=1,stage="publish",workflow_stage="publish")
    return cases

def snapshot(entry):
    t,w,j=entry
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage,last_error) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_object('state',state,'attempts',attempts,'max_attempts',max_attempts,
        'token',lease_token IS NOT NULL,'lease',lease_until IS NOT NULL,'finished',finished_at IS NOT NULL,
        'error',last_error) FROM vr2_jobs WHERE id='{j}'),
      'mirror',(SELECT jsonb_build_array(status,error_message,lease_owner,lease_until IS NOT NULL,heartbeat_at IS NOT NULL) FROM subtitle_jobs WHERE id='{j}'),
      'events',(SELECT COALESCE(jsonb_agg(details ORDER BY created_at,id),'[]') FROM workflow_events WHERE job_id='{j}' AND kind='job.failed_attempt'),
      'claim_count',(SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.claimed')
      )"""))

def run_c(db):
    out=subprocess.check_output([str(BINARY),"reconcile-exhausted",db],text=True,timeout=40)
    assert out.startswith("changed:"),out
    return int(out.split(":")[1])

def verify(cases,initial):
    result={}
    for label,(entry,eligible) in cases.items():
        s=snapshot(entry)
        assert s["claim_count"]==0,(label,s)
        if eligible:
            assert s["job"]["state"]=="failed" and s["job"]["error"]==FAILURE and s["job"]["finished"]
            assert not s["job"]["lease"] and not s["job"]["token"]
            assert s["job"]["attempts"]==initial[label]["job"]["attempts"]
            assert s["events"]==[{"stage":initial[label]["flow"][1] if label not in ("parallel_echo","parallel_youdub") else "dubbing",
                "attempts":s["job"]["attempts"],"state":"failed","reason":"lease_attempt_budget_exhausted"}],s
            if label.startswith("parallel_"):
                assert s["flow"]==initial[label]["flow"] and s["task"]==initial[label]["task"]
            else:
                assert s["flow"][0]=="failed" and s["flow"][2]==FAILURE
                if label=="cleanup-published":assert s["task"]==initial[label]["task"]
                else:assert s["task"]==["failed","V2_WORKFLOW_FAILED",FAILURE]
            if label=="subtitle-mirror":assert s["mirror"]==["failed",FAILURE,None,False,True]
            elif label=="subtitle-unrelated":assert s["mirror"]==initial[label]["mirror"]
        else:assert s==initial[label],(label,s,initial[label])
        result[label]=s
    return result

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-exhausted-") as tmp:
        root=Path(tmp);(root/".asr-broker-v1").write_text("fixture disables broker directory")
        guard=root/"guard.c";guard.write_text(GUARD);so=root/"guard.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(guard),"-o",str(so)],check=True)
        setting("workflow.global_pause",{"paused":True})
        setting("youtube.settings",{"home_scan_enabled":False})
        setting("storage.retention",{"days":0})
        rust=fixture();initial={k:snapshot(v[0]) for k,v in rust.items()}
        n=sum(v[1] for v in rust.values())
        log=root/"rust-worker.log";guardlog=root/"guard.log"
        env=dict(f.env_for(root,db),VIDEOROLL_V2_REMOTE_RENDER="true",
                 VIDEOROLL_V2_SOURCE_SCANNER="false",VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="false",
                 VIDEOROLL_V2_DUBBING_BACKEND="",LD_PRELOAD=str(so),
                 GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(guardlog),RUST_LOG="warn")
        # All fixtures synthetic, global pause prevents any stage claim.
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
        with log.open("wb") as stream:
            p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
            try:
                wait(lambda:sql("SELECT count(*) FROM workflow_events WHERE kind='job.failed_attempt' AND details->>'reason'='lease_attempt_budget_exhausted'")==str(n),seconds=30)
                assert p.poll() is None
                assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
                assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
            finally:stop(p)
        marks=guardlog.read_text().splitlines()
        assert "allow-pg" in marks and "deny-unix" in marks,marks
        assert set(marks)<= {"allow-pg","deny-unix"},marks
        assert (root/".asr-broker-v1").is_file()
        rust_result=verify(rust,initial)
        c=fixture();initial_c={k:snapshot(v[0]) for k,v in c.items()}
        with ThreadPoolExecutor(max_workers=4) as pool:
            counts=list(pool.map(lambda _:run_c(db),range(4)))
        assert sum(counts)==n,counts
        assert run_c(db)==0
        assert verify(c,initial_c)==rust_result
        print("PASS real paused Rust global Worker / C exhausted maintenance parity and concurrent idempotence",flush=True)

        # Explicit DB race: candidate appears eligible, Task lock blocks C;
        # same owner changes workflow generation before allowing C lock.
        race=seed(source="local",state="running",attempts=1,until="now()-interval '1 minute'")
        with subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                              text=True,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,bufsize=1) as holder:
            holder.stdin.write(f"BEGIN; SELECT id FROM tasks WHERE id='{race[0]}' FOR UPDATE; SELECT 'locked';\n")
            holder.stdin.flush()
            assert holder.stdout.readline().strip()==race[0]
            assert holder.stdout.readline().strip()=="locked"
            with ThreadPoolExecutor(max_workers=1) as pool:
                pending=pool.submit(run_c,db)
                time.sleep(.5)
                assert not pending.done(),"candidate should wait for Task fence"
                holder.stdin.write(f"UPDATE vr2_workflows SET generation=2 WHERE id='{race[1]}'; COMMIT;\n")
                holder.stdin.flush()
                assert pending.result(timeout=15)==0
            holder.stdin.close();holder.wait(timeout=10)
        assert snapshot(race)["job"]["state"]=="running"
        assert not snapshot(race)["events"]
        # C-only first-page limit, since global original Worker loops and
        # would process more than one page before process termination.
        sql("""WITH items AS MATERIALIZED (
          SELECT gen_random_uuid() t,gen_random_uuid() w,gen_random_uuid() j FROM generate_series(1,101)
        ), tasks_insert AS (
          INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          SELECT t,'local','authorized','created','rust' FROM items RETURNING id
        ), flow_insert AS (
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
          SELECT i.w,i.t,1,'running','download' FROM items i JOIN tasks_insert t ON t.id=i.t RETURNING id
        ) INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,runtime_engine,status,attempt_count,max_attempts)
          SELECT i.j,i.w,i.t,'download',1,'exhausted-page:'||i.j::text,'rust-v2','pending',1,1
          FROM items i JOIN flow_insert w ON w.id=i.w""")
        assert run_c(db)==100
        assert run_c(db)==1
        assert run_c(db)==0
        assert sql("SELECT count(*) FROM operation_inbox WHERE operation_key LIKE 'exhausted-page:%' AND status='failed'")=="101"
        assert sql("SELECT count(*) FROM assets")=="0"
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        print("PASS expired maintenance task-lock generation recheck, 100-row bound, no claims or media")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
