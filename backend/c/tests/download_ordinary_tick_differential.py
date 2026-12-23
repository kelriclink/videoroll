#!/usr/bin/env python3
"""One ordinary queue iteration; exact claim/execute lease, offline fixtures."""
import json
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer

import source_recovery_differential as f
from download_ordinary_claim_differential import seed,sql
from download_ordinary_next_differential import events,setting,retire
from download_ordinary_run_differential import FAKE,setup,snapshot
from download_ordinary_reuse_differential import item,snap,wait,stop
from download_ordinary_historical_differential import historical
from downloaded_cover_differential import Proxy

def tick(env, yes=True, settled=None):
    p=subprocess.run([str(f.C),"download-ordinary-tick"],env=env,
        capture_output=True,text=True,timeout=50)
    assert p.returncode==0,p
    assert f"processed: {'yes' if yes else 'no'}" in p.stdout,p
    if settled is not None: assert f"settled: {'yes' if settled else 'no'}" in p.stdout,p
    return p

def rust_run(e,env):
    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]],
        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
    try:wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{e[2]}'") in ("succeeded","failed"))
    finally:stop(p)

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    threading.Thread(target=proxy.serve_forever,daemon=True).start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-tick-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=160x90:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            (root/"info.json").write_text(json.dumps({"id":"0123456789A","title":"fixture",
                "duration":1,"thumbnail":"http://i.ytimg.com/blue"}))
            setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False,
                     "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            env=dict(f.env_for(root,db),VIDEOROLL_V2_SUBTITLE_SLOTS="1")
            tick(env,False,False)
            # Already registered local asset, actual Rust/C receipt parity.
            a=item(root,media);e=(a["task"],a["flow"],a["job"]);rust_run(e,env);expected=snap(a)
            b=item(root,media);e=(b["task"],b["flow"],b["job"])
            tick(env,True,True)
            assert snap(b)==expected and events(e)==1,(snap(b),expected)
            tick(env,False,False)
            # Fresh and historical real media (fake downloader, actual ffprobe),
            # normal terminal failure; every result uses one claim only.
            for mode in ("sidecar","historical","failure"):
                setting("workflow.global_pause",{"paused":False})
                results=[]
                for backend in ("rust","c"):
                    if mode=="historical": e,case_env,key,asset=historical(root,db,media,"sidecar")
                    else: e,case_env=setup(root,db,media,mode)
                    if backend=="rust":rust_run(e,case_env)
                    else:tick(case_env,True,mode!="failure")
                    results.append(snapshot(e))
                    assert events(e)==1
                    if mode=="historical":
                        assert (root/key).read_bytes()==media.read_bytes()
                        assert sql(f"SELECT count(*) FROM assets WHERE id='{asset}'")=="1"
                    assert Path(case_env["CALLS"]).read_text().splitlines()==["native"]
                assert results[0]==results[1],(mode,results)
                print("PASS tick Rust/C",mode,flush=True)
            # Unsupported historical namespace and zero file cannot strand a
            # lease, destroy data, or monopolize the next eligible task.
            for mode in ("namespace","empty"):
                a=item(root,media,source="youtube" if mode=="empty" else "local");e=(a["task"],a["flow"],a["job"])
                dest=root/a["key"]
                if mode=="namespace":
                    new="v2/unmigrated/"+a["task"]+"/source.mp4"
                    (root/new).parent.mkdir(parents=True);dest.rename(root/new);dest=root/new
                    sql(f"UPDATE assets SET storage_key='{new}' WHERE id='{a['asset']}'")
                else:dest.write_bytes(b"")
                before=dest.read_bytes()
                sql(f"UPDATE operation_inbox SET last_error='prior' WHERE id='{e[2]}'")
                sql(f"UPDATE tasks SET priority=200 WHERE id='{e[0]}'")
                other=item(root,media);other_e=(other["task"],other["flow"],other["job"])
                tick(env,True,False)
                assert sql(f"SELECT status||':'||attempt_count||':'||COALESCE(last_error,'')||':'||(lease_token IS NULL AND lease_until IS NULL)::text FROM operation_inbox WHERE id='{e[2]}'")=="pending:0:prior:true"
                assert sql(f"SELECT (available_at>now()+interval '40 seconds')::text FROM operation_inbox WHERE id='{e[2]}'")=="true"
                assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{e[2]}' AND kind='job.ordinary_scope_deferred'")=="1"
                assert dest.read_bytes()==before
                tick(env,True,True);assert events(other_e)==1
                retire(e)
            # Paused gate before claim and remote deployment guard.
            e,case_env=setup(root,db,media,"hold")
            setting("workflow.global_pause",{"paused":True})
            tick(case_env,False,False);assert events(e)==0
            setting("workflow.global_pause",{"paused":False})
            tick(dict(case_env,VIDEOROLL_V2_REMOTE_RENDER="true"),False,False)
            # A real transfer holds global capacity; a second worker cannot
            # duplicate the same acquisition, pause refunds the live attempt.
            p=subprocess.Popen([str(f.C),"download-ordinary-tick"],env=case_env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            try:
                wait(lambda:Path(case_env["READY"]).exists())
                tick(case_env,False,False)
                setting("workflow.global_pause",{"paused":True})
                p.communicate(timeout=25)
                assert p.returncode==0
                s=snapshot(e);assert s["job"]["state"]=="pending" and s["job"]["attempts"]==0 and s["subtitle"] is None,s
                assert events(e)==1
            finally:stop(p)
            retire(e);setting("workflow.global_pause",{"paused":False})
            # Workflow configuration drifts in the claim transaction: the
            # exact lease is returned without consuming retries or work.
            e,case_env=setup(root,db,media,"hold")
            sql(f"""CREATE FUNCTION fixture_drift_tick() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.job_id='{e[2]}' AND NEW.kind='job.claimed' THEN
                  UPDATE vr2_workflows SET configuration=jsonb_set(configuration,'{{manual_download_only}}','true'::jsonb) WHERE id=NEW.workflow_id;
                END IF; RETURN NEW; END $$;
                CREATE TRIGGER fixture_drift_tick AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_drift_tick()""")
            tick(case_env,True,False)
            assert not Path(case_env["CALLS"]).exists()
            assert sql(f"SELECT status||':'||attempt_count||':'||(lease_token IS NULL AND lease_until IS NULL)::text FROM operation_inbox WHERE id='{e[2]}'")=="pending:0:true"
            assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{e[2]}' AND kind='job.ordinary_scope_deferred'")=="1"
            sql("DROP TRIGGER fixture_drift_tick ON workflow_events; DROP FUNCTION fixture_drift_tick()")
            retire(e)
            # Exact claimed lease revoked before processing: trigger creates
            # replacement token within claim transaction. No I/O/settlement.
            e,case_env=setup(root,db,media,"hold")
            sql(f"""CREATE FUNCTION fixture_revoke_tick() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.job_id='{e[2]}' AND NEW.kind='job.claimed' THEN
                  UPDATE operation_inbox SET lease_token=gen_random_uuid() WHERE id=NEW.job_id;
                END IF; RETURN NEW; END $$;
                CREATE TRIGGER fixture_revoke_tick AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_revoke_tick()""")
            p=subprocess.run([str(f.C),"download-ordinary-tick"],env=case_env,capture_output=True,text=True,timeout=25)
            assert p.returncode!=0,p
            assert not Path(case_env["CALLS"]).exists()
            assert events(e)==1 and snapshot(e)["job"]["state"]=="running"
            assert snapshot(e)["subtitle"] is None
            sql("DROP TRIGGER fixture_revoke_tick ON workflow_events; DROP FUNCTION fixture_revoke_tick()")
            retire(e)
            tick(env,False,False)
            print("PASS ordinary tick: one claim, reuse/fresh/historical/failure, bounded unsupported refund, remote/paused/empty, duplicate rejected, pause refunded, stale before I/O")
    finally:
        proxy.shutdown();proxy.server_close()
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__": main()
