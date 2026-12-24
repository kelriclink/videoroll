#!/usr/bin/env python3
"""Private synthetic first mutable log operation after owned startup.

Actual Rust historical trial provides the two-line log and mutable ledger
oracle. C performs startup then the one fixed log append/register only;
it never settles the subtitle stage or starts a model/media/render job.
"""
import datetime as dt
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import tempfile
import time
from uuid import uuid4

import canonical_import_presets_wire as wire
import native_subtitle_tick_new_differential as b64
import native_subtitle_fresh_log_differential as b65
import native_subtitle_reuse_differential as reuse
import native_subtitle_new_start_differential as new
import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY, sql, setting

CFG = dict(reuse.CFG, native_subtitle_fixture_v1="startup_fresh_log_append")
LOCK = 66006001


def fixture(root):
    x = reuse.fixture(root, config=CFG)
    t, _, j = x["ids"]
    sql(f"DELETE FROM subtitle_jobs WHERE id='{j}'; DELETE FROM assets WHERE task_id='{t}' AND storage_key='{x['log']}'")
    (root / x["log"]).unlink()
    return x


def scoped_running(x):
    t,w,j = x["ids"]
    assert sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'") == "running"
    assert sql(f"SELECT count(*) FROM subtitle_jobs WHERE id='{j}' AND task_id='{t}' AND status='running'") == "1"
    assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'") == "0"
    assert not (x["root"]/x["raw"]).exists()


def ledger(x):
    data = json.loads(sql(f"""SELECT COALESCE(jsonb_agg(jsonb_build_object(
      'task',task_id,'kind',kind,'key',storage_key,'sha',sha256,'size',size_bytes,
      'duration',duration_ms,'created',created_at IS NOT NULL,'id',length(id::text)=36)),'[]')
      FROM assets WHERE storage_key='{x['log']}'"""))
    assert sql(f"SELECT count(*) FROM storage_objects WHERE storage_key='{x['log']}'") == "0"
    return reuse.normalize(x,data)


def prove_line(x, before, after):
    lines = (x["root"]/x["log"]).read_bytes().splitlines(keepends=True)
    assert len(lines)==2 and lines[0]==b65.header(x)
    m = re.fullmatch(rb"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d{3}|\.\d{6}|\.\d{9})?\+00:00) subtitle processing finished; cues=0\n",lines[1])
    assert m, "unexpected original_log line"
    stamp = dt.datetime.fromisoformat(m[1].decode())
    assert before-dt.timedelta(seconds=1)<=stamp<=after+dt.timedelta(seconds=1)
    return lines[0].replace(x["ids"][2].encode(),b"JOB"), b"UTC subtitle processing finished; cues=0\n"


def start_c(root, env, db, x, token, tag="", mode="direct"):
    t,w,j=x["ids"]
    return b64.trace_process(root,env,"append-c-"+j+tag,
        [str(BINARY),"fixture-start-fresh-log-append",db,t,w,j,token,"2",x["op"],str(root),
         "SYNTHETIC_SUBTITLE_FRESH_LOG_APPEND_V1",mode])


def run_c(root, env, pg, db, x, token, expected=0, tag="", boundary=False):
    b65.finish_c(start_c(root,env,db,x,token,tag),pg,expected,boundary)


def wait_for(q):
    for _ in range(120):
        if sql(q) == "1": return
        time.sleep(.03)
    raise AssertionError("private fixture observation lock not reached")


def advisory_holder(pg):
    proc=subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec","-i",pg.container,
        "psql","-U","postgres","-v","ON_ERROR_STOP=1","-q"],env=pg.env,
        stdin=subprocess.PIPE,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,text=True)
    try:
        proc.stdin.write(f"SELECT pg_advisory_lock({LOCK});\n");proc.stdin.flush()
        wait_for(f"SELECT count(*) FROM pg_locks WHERE locktype='advisory' AND objid={LOCK} AND granted")
        return proc
    except BaseException:
        proc.stdin.close();proc.terminate();proc.wait(timeout=10);raise


def release_holder(proc):
    if proc.poll() is None:
        try:
            proc.stdin.write(f"SELECT pg_advisory_unlock({LOCK});\n\\q\n");proc.stdin.flush()
        finally:
            proc.stdin.close()
        try: assert proc.wait(timeout=10)==0
        except subprocess.TimeoutExpired:
            proc.terminate();proc.wait(timeout=10);raise


def start_barrier(root,env,pg,db,x,token,tag):
    holder=advisory_holder(pg)
    instance=None
    try:
        instance=start_c(root,env,db,x,token,tag,"barrier")
        wait_for(f"SELECT count(*) FROM pg_locks WHERE locktype='advisory' AND objid={LOCK} AND NOT granted")
        scoped_running(x);b65.no_registration(x)
        assert (root/x["log"]).read_bytes()==b65.header(x)
        return holder,instance
    except BaseException:
        release_holder(holder)
        if instance is not None: wire.stop(instance)
        raise


def finish_barrier(holder,instance,pg,expected):
    release_holder(holder)
    b65.finish_c(instance,pg,expected)


def positive(root,env,pg,db):
    setting("workflow.global_pause",{"paused":False})
    r,c=fixture(root),fixture(root)
    before=dt.datetime.now(dt.timezone.utc)
    _,rust_capture=b65.observe_rust(root,env,pg,r)
    setting("workflow.global_pause",{"paused":False})
    token=b65.claimed(c)
    run_c(root,env,pg,db,c,token)
    after=dt.datetime.now(dt.timezone.utc)
    assert rust_capture==new.capture(c)
    assert prove_line(r,before,after)==prove_line(c,before,after)
    expected=[{"task":"TASK","kind":"log","key":"log/TASK/subtitle_JOB.log","sha":None,"size":None,"duration":None,"created":True,"id":True}]
    assert ledger(r)==ledger(c)==expected
    scoped_running(c)
    before_state=reuse.exact(c);before_file=(root/c["log"]).read_bytes()
    run_c(root,env,pg,db,c,token,1,"-repeat")
    assert reuse.exact(c)==before_state and (root/c["log"]).read_bytes()==before_file
    print("PASS actual Rust two-line UTC log and mutable ledger vs C owned-header append; startup projection, no C settlement, replay refused",flush=True)
    return r


def guards(root,env,pg,db,foreign_task):
    # All changes occur in the post-mirror/pre-append observation barrier,
    # never by substituting a preexisting file for the owned B65 header.
    for mode in ("extra","inode","hardlink","parent-symlink","stale","expired","mirror-pin",
                 "mutable","immutable","foreign","registry"):
        x=fixture(root);token=b65.claimed(x);t,w,j=x["ids"]
        holder,instance=start_barrier(root,env,pg,db,x,token,"-"+mode)
        path=root/x["log"];retained=path.with_name("retained-owned")
        try:
            if mode=="extra":
                with path.open("ab") as file: file.write(b"fixture extra bytes")
            elif mode=="inode":
                path.rename(retained);path.write_bytes(b65.header(x))
                assert path.stat().st_ino!=retained.stat().st_ino
            elif mode=="hardlink": os.link(path,retained)
            elif mode=="parent-symlink":
                parent=path.parent;other=parent.with_name(parent.name+"-retained")
                parent.rename(other);parent.symlink_to(other,target_is_directory=True)
            elif mode=="stale":
                sql(f"UPDATE operation_inbox SET lease_token='{uuid4()}' WHERE id='{j}'")
            elif mode=="expired":
                sql(f"UPDATE operation_inbox SET lease_until=clock_timestamp()-interval '1 second' WHERE id='{j}'")
            elif mode=="mirror-pin":
                sql(f"UPDATE subtitle_jobs SET logs_key='fixture-wrong-key' WHERE id='{j}'")
            elif mode in ("mutable","immutable","foreign"):
                task=foreign_task if mode=="foreign" else t
                sha=f"'{reuse.SHA}'" if mode=="immutable" else "NULL"
                sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256) VALUES(gen_random_uuid(),'{task}','log','{x['log']}',{sha})")
            else:
                sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{x['log']}','{reuse.SHA}',{len(reuse.TEXT)},'deleting',now())")
            before=reuse.exact(x);expected_bytes=path.read_bytes()
            ledger_before=sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]')::text FROM assets a WHERE storage_key='{x['log']}'")
            finish_barrier(holder,instance,pg,1);holder=None;instance=None
            assert reuse.exact(x)==before and path.read_bytes()==expected_bytes
            assert sql(f"SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]')::text FROM assets a WHERE storage_key='{x['log']}'")==ledger_before
            if mode in ("inode","hardlink"): assert retained.read_bytes()==b65.header(x)
        finally:
            if holder is not None: release_holder(holder)
            if instance is not None: wire.stop(instance)

    # The native/mirror leases expire after the third transaction starts
    # waiting on a real Task lock; no appended bytes/ledger are admitted.
    x=fixture(root);token=b65.claimed(x);t,w,j=x["ids"]
    holder,instance=start_barrier(root,env,pg,db,x,token,"-lock-expiry")
    lock=None
    try:
        sql(f"UPDATE operation_inbox SET lease_until=clock_timestamp()+interval '3 seconds' WHERE id='{j}';"
            f"UPDATE subtitle_jobs SET lease_until=clock_timestamp()+interval '3 seconds' WHERE id='{j}'")
        lock=subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec",pg.container,
            "psql","-U","postgres","-v","ON_ERROR_STOP=1","-q","-c",
            f"BEGIN; SELECT id FROM tasks WHERE id='{t}' FOR UPDATE; SELECT pg_sleep(5); COMMIT;"],
            env=pg.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        wait_for(f"SELECT count(*) FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%{t}%'")
        release_holder(holder);holder=None
        wait_for("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT id FROM tasks WHERE id=%'")
        b65.finish_c(instance,pg,1);instance=None
        assert lock.wait(timeout=10)==0
        assert (root/x["log"]).read_bytes()==b65.header(x);b65.no_registration(x);scoped_running(x)
    finally:
        if holder is not None: release_holder(holder)
        if instance is not None: wire.stop(instance)
        if lock is not None and lock.poll() is None: lock.terminate();lock.wait(timeout=10)

    # INSERT and deferred COMMIT failures occur after actual append. Never
    # truncate the line/header; leave stage/mirror running, ledger absent.
    for deferred in (False,True):
        x=fixture(root);token=b65.claimed(x);t,w,j=x["ids"]
        trigger=("CREATE CONSTRAINT TRIGGER fixture_b66_fail AFTER INSERT ON assets DEFERRABLE INITIALLY DEFERRED"
                 if deferred else "CREATE TRIGGER fixture_b66_fail BEFORE INSERT ON assets")
        sql(f"""CREATE FUNCTION fixture_b66_fail() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.task_id='{t}' AND NEW.kind='log' THEN RAISE EXCEPTION 'fixture mutable ledger failure'; END IF;
          RETURN NEW; END $$; {trigger} FOR EACH ROW EXECUTE FUNCTION fixture_b66_fail()""")
        try:
            before=dt.datetime.now(dt.timezone.utc)
            run_c(root,env,pg,db,x,token,1,"-commit" if deferred else "-insert")
            prove_line(x,before,dt.datetime.now(dt.timezone.utc));b65.no_registration(x);scoped_running(x)
            frozen=reuse.exact(x);contents=(root/x["log"]).read_bytes()
            run_c(root,env,pg,db,x,token,1,"-no-retry")
            assert reuse.exact(x)==frozen and (root/x["log"]).read_bytes()==contents
        finally:
            sql("DROP TRIGGER fixture_b66_fail ON assets; DROP FUNCTION fixture_b66_fail()")

    # Existing log and boundary are refused before service mutation.
    x=fixture(root);token=b65.claimed(x);path=root/x["log"];path.write_bytes(b65.header(x))
    frozen=reuse.exact(x)
    run_c(root,env,pg,db,x,token,1,"-existing")
    assert path.read_bytes()==b65.header(x) and reuse.exact(x)==frozen
    run_c(root,env,pg,db+"&connect_timeout=1",x,token,2,"-extra-dsn",True)
    marker=env["VIDEOROLL_B65_PRIVATE_ID"];wrong=("1" if marker[0]=="0" else "0")+marker[1:]
    run_c(root,dict(env,VIDEOROLL_B65_PRIVATE_ID=wrong),pg,db,x,token,1,"-wrong-identity")
    assert reuse.exact(x)==frozen
    assert not list(root.rglob(".vr-new-*")) and not list(root.rglob(".checkpoint-*"))
    print("PASS scoped post-start guards: inode/extra bytes/hardlink/parent path, stale/expiry and real lock wait, mirror/ledger/registry collisions, failed INSERT/COMMIT retain append, replay/boundary no retries",flush=True)


def main():
    if not __debug__: raise RuntimeError("fixture requires assertions enabled")
    parent=os.environ.get("VIDEOROLL_B65_PARENT_NETNS","")
    assert re.fullmatch(r"net:\[[0-9]{1,20}\]",parent)
    assert os.readlink("/proc/self/ns/net")!=parent
    binaries=[f.RUST.resolve(strict=True),BINARY.resolve(strict=True)]
    assert binaries[0]!=binaries[1] and all(p.is_file() and p.is_relative_to(wire.ROOT) for p in binaries)
    f.RUST=binaries[0];globals()["BINARY"]=binaries[1]
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-tick-new-",dir="/tmp") as tmp:
        root=Path(tmp)
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C"}
        wire.namespace(env)
        pg=wire.PrivatePG(root,env);old_sh,old_container=f.sh,f.CONTAINER
        try:
            db=pg.start();f.CONTAINER=pg.container
            def private_sh(*args,**kwargs):
                assert not kwargs and len(args)>=3 and args[:3]==("docker","exec",pg.container)
                return pg.docker(*args[1:],stdout=subprocess.PIPE,text=True).stdout.strip()
            f.sh=private_sh
            marker=secrets.token_hex(32)
            sql("CREATE TABLE fixture_b65_private_identity(marker text PRIMARY KEY);"
                f"INSERT INTO fixture_b65_private_identity VALUES('{marker}')")
            run_env=dict(new.env_for(root,db),**env,VIDEOROLL_B65_PARENT_NETNS=parent,VIDEOROLL_B65_PRIVATE_ID=marker)
            setting("subtitle.auto_profile",new.old.PROFILE);setting("subtitle.asr",{});setting("subtitle.translate",{})
            b64.setup_capture()
            r=positive(root,run_env,pg,db)
            guards(root,run_env,pg,db,r["ids"][0])
        finally:
            f.sh,f.CONTAINER=old_sh,old_container;pg.close()
        print("PASS actual private Unix PG traces, owned container removed",flush=True)


if __name__=="__main__": main()
