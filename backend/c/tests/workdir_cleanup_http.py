"""Rust/C workdir cleanup against private PostgreSQL and temporary directories."""
from contextlib import ExitStack
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import json
import os
import subprocess
import tempfile
import time
import source_recovery_differential as f
from bilibili_p2_admission_differential import init

P = "/api/v1/maintenance/workdir/cleanup"
ACTIVE_TASK = "a0000000-0000-4000-8000-000000000001"
DONE_TASK = "a0000000-0000-4000-8000-000000000002"
ACTIVE_JOB = "b0000000-0000-4000-8000-000000000001"
DONE_JOB = "b0000000-0000-4000-8000-000000000002"
RECOVERY_TASK = "c0000000-0000-4000-8000-000000000003"
RECOVERY_JOB = "d0000000-0000-4000-8000-000000000003"
OLD = 1600000000


def request(port, auth=True):
    headers = {"x-videoroll-v2-internal-token": f.TOKEN} if auth else {}
    try:
        res = urlopen(Request(f"http://127.0.0.1:{port}{P}", method="POST", headers=headers), timeout=120)
    except HTTPError as err:
        res = err
    with res:
        return res.status, json.load(res)


def make_dir(root, kind, name, data=b"x", old=True, link=None):
    path = root / kind / name
    path.mkdir(parents=True)
    (path / "nest").mkdir()
    (path / "nest" / "file").write_bytes(data)
    if link is not None:
        (path / "nest" / "external").symlink_to(link, target_is_directory=True)
    if old:
        for obj in (path / "nest" / "file", path / "nest", path):
            os.utime(obj, (OLD, OLD))
    return path


def setup(root, outside):
    make_dir(root, "subtitle", ACTIVE_JOB)
    make_dir(root, "subtitle", DONE_JOB, b"complete", old=False)
    make_dir(root, "youtube", "old-stale", b"stale")
    make_dir(root, "render", "old-link", b"symlink", link=outside)
    make_dir(root, "youtube", "recent", b"recent", old=False)


def main():
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-cleanup-http-")))
        outside = root / "outside"
        outside.mkdir()
        (outside / "keep").write_text("protected")
        db = init(root)
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES('{ACTIVE_TASK}','local','own','failed','rust'),
                ('{DONE_TASK}','local','own','failed','rust');
          INSERT INTO subtitle_jobs(id,task_id,status) VALUES
                ('{ACTIVE_JOB}','{ACTIVE_TASK}','running'),('{DONE_JOB}','{DONE_TASK}','completed')""")
        outputs = []
        for binary in (f.RUST, f.C):
            tree = root / binary.name
            tree.mkdir()
            setup(tree, outside)
            env = dict(f.env_for(root,db), VIDEOROLL_V2_WORK_DIR=str(tree),
                       VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP="true")
            with patch.object(f,"env_for",return_value=env):
                instance = f.start(binary,root,db)
            stack.callback(f.stop,instance)
            assert request(instance[2],False)[0] == 401
            f.sql("""INSERT INTO app_settings(key,value_json) VALUES
                  ('orchestrator.workdir_maintenance','{"lock_owner":"other","lock_until":"9999-01-01T00:00:00Z"}')
                  ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json""")
            assert (busy := request(instance[2]))[0] == 409, (binary,busy)
            assert (tree / "youtube" / "old-stale").exists()
            f.sql("DELETE FROM app_settings WHERE key='orchestrator.workdir_maintenance'")
            status, result = request(instance[2])
            assert status == 200, (binary,status,result)
            expected = {"subtitle/"+DONE_JOB, "youtube/old-stale", "render/old-link"}
            assert set(result["deleted_paths"]) == expected, result
            assert result["deleted_dirs"] == 3 and result["deleted_bytes"] == 20 and not result["errors"], result
            assert (outside / "keep").read_text() == "protected"
            assert (tree / "subtitle" / ACTIVE_JOB / "nest" / "file").exists()
            assert (tree / "youtube" / "recent" / "nest" / "file").exists()
            assert not (tree / ".videoroll-cleanup").exists()
            outputs.append((result["deleted_dirs"],result["deleted_bytes"],sorted(result["deleted_paths"]),
                            result["scanned_dirs"],result["reclaimable_dirs"]))
            print("PASS",binary.name,"auth, contention, active/recent retention and symlinks",flush=True)
            # More than 50 eligible candidates must leave the remainder for a later call.
            batch = root / (binary.name + "-batch")
            batch.mkdir()
            for i in range(53):
                make_dir(batch,"youtube",f"stale-{i:02}",b"z")
            f.stop(instance)
            stack.pop_all() if False else None
            env["VIDEOROLL_V2_WORK_DIR"] = str(batch)
            with patch.object(f,"env_for",return_value=env):
                instance = f.start(binary,root,db)
            stack.callback(f.stop,instance)
            status, result = request(instance[2])
            assert status == 200 and result["deleted_dirs"] == 50, result
            assert result["errors"] == ["cleanup batch limited to 50 directories; retry for remaining paths"], result
            assert len(list((batch / "youtube").iterdir())) == 3
            status, result = request(instance[2])
            assert status == 200 and result["deleted_dirs"] == 3, result
            print("PASS",binary.name,"50 directory limit and next run",flush=True)
        # Test-only linker wrapper forces an unlink failure after admission.
        # The directory must be restored and the response must describe the
        # possibility of partial removal.
        failtree = root / "failure"
        failtree.mkdir()
        failed = make_dir(failtree,"youtube","old-failure",b"old")
        (failed / "nest" / "blocked").write_text("keep")
        for path in (failed / "nest" / "blocked", failed / "nest", failed):
            os.utime(path,(OLD,OLD))
        env = dict(f.env_for(root,db), VIDEOROLL_V2_WORK_DIR=str(failtree),
                   VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP="true",
                   VIDEOROLL_TEST_UNLINK_FAILURE="blocked")
        with patch.object(f,"env_for",return_value=env):
            instance = f.start(f.C.parent / "workdir-cleanup-offline",root,db)
        stack.callback(f.stop,instance)
        status, result = request(instance[2])
        assert status == 200 and result["deleted_dirs"] == 0, result
        assert result["errors"] == ["youtube/old-failure: cleanup incomplete; some files may have been removed"], result
        assert (failed / "nest" / "blocked").read_text() == "keep"
        assert not (failtree / ".videoroll-cleanup").exists()
        print("PASS failed unlink restores directory and reports incomplete cleanup",flush=True)
        stucktree = root / "quarantine"
        stucktree.mkdir()
        blocked = make_dir(stucktree,"youtube","stuck",b"old")
        (blocked / "nest" / "blocked").write_text("keep")
        for path in (blocked / "nest" / "blocked", blocked / "nest", blocked):
            os.utime(path,(OLD,OLD))
        env["VIDEOROLL_V2_WORK_DIR"] = str(stucktree)
        env["VIDEOROLL_TEST_REPLACEMENT_DIR"] = str(blocked)
        with patch.object(f,"env_for",return_value=env):
            instance = f.start(f.C.parent / "workdir-cleanup-offline",root,db)
        stack.callback(f.stop,instance)
        status,result = request(instance[2])
        assert status == 200 and result["deleted_dirs"] == 0, result
        assert result["errors"] == ["youtube/stuck: cleanup incomplete; inspect .videoroll-cleanup"], result
        stages = list((stucktree / ".videoroll-cleanup").iterdir())
        assert len(stages)==1 and (stages[0] / "origin").read_text()=="youtube/stuck"
        assert (stages[0] / "content" / "nest" / "blocked").read_text()=="keep"
        assert blocked.is_dir()
        print("PASS replacement blocks restore and retains original path in quarantine",flush=True)
        crashtree = root / "crash"
        crashtree.mkdir()
        crash = make_dir(crashtree,"youtube",RECOVERY_TASK,b"old")
        (crash / "nest" / "blocked").write_text("keep")
        for path in (crash / "nest" / "blocked", crash / "nest", crash):
            os.utime(path,(OLD,OLD))
        env["VIDEOROLL_V2_WORK_DIR"] = str(crashtree)
        env.pop("VIDEOROLL_TEST_REPLACEMENT_DIR",None)
        env["VIDEOROLL_TEST_KILL_ON_UNLINK"] = "true"
        with patch.object(f,"env_for",return_value=env):
            instance = f.start(f.C.parent / "workdir-cleanup-offline",root,db)
        stack.callback(f.stop,instance)
        try:
            request(instance[2])
            raise AssertionError("injected worker crash did not interrupt request")
        except OSError:
            pass
        instance[0].wait(timeout=5)
        stages=list((crashtree / ".videoroll-cleanup").iterdir())
        assert len(stages)==1 and (stages[0] / "origin").read_text()=="youtube/"+RECOVERY_TASK
        assert (stages[0] / "content" / "nest" / "blocked").read_text()=="keep"
        print("PASS process crash retains original path and remaining files",flush=True)
        # After the crash, a new active task must prevent a recovered
        # directory from being deleted on the next cleanup.
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
              VALUES('{RECOVERY_TASK}','local','own','failed','rust');
              INSERT INTO subtitle_jobs(id,task_id,status)
              VALUES('{RECOVERY_JOB}','{RECOVERY_TASK}','running');
              UPDATE app_settings SET value_json=jsonb_set(value_json,'{{lock_until}}',
                  '"2000-01-01T00:00:00Z"'::jsonb) WHERE key='orchestrator.workdir_maintenance'""")
        env.pop("VIDEOROLL_TEST_KILL_ON_UNLINK",None)
        env.pop("VIDEOROLL_TEST_UNLINK_FAILURE",None)
        with patch.object(f,"env_for",return_value=env):
            instance=f.start(f.C,root,db)
        stack.callback(f.stop,instance)
        status,result=request(instance[2])
        assert status==200 and result["deleted_dirs"]==0 and not result["errors"],result
        assert (crash / "nest" / "blocked").read_text()=="keep"
        assert not (crashtree / ".videoroll-cleanup").exists()
        print("PASS crash recovery restores and rechecks newly active task",flush=True)
        slowtree=root/"slow"
        slowtree.mkdir()
        slow=make_dir(slowtree,"youtube","slow-delete",b"old")
        for i in range(7):
            file=slow/"nest"/f"delay-{i}"
            file.write_text("x")
            os.utime(file,(OLD,OLD))
        os.utime(slow/"nest",(OLD,OLD))
        os.utime(slow,(OLD,OLD))
        env["VIDEOROLL_V2_WORK_DIR"]=str(slowtree)
        env["VIDEOROLL_TEST_DELAY_UNLINK"]="true"
        env["WORKDIR_MAINTENANCE_LOCK_TTL_SECONDS"]="30"
        with patch.object(f,"env_for",return_value=env):
            instance=f.start(f.C.parent/"workdir-cleanup-offline",root,db)
        stack.callback(f.stop,instance)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future=pool.submit(request,instance[2])
            end=time.monotonic()+12
            while time.monotonic()<end:
                stage=slowtree/".videoroll-cleanup"
                if stage.exists() and any((item/"content").exists() for item in stage.iterdir()):
                    break
                time.sleep(.1)
            else:
                raise AssertionError("cleanup stage did not appear")
            initial=f.sql("SELECT value_json->>'lock_until' FROM app_settings WHERE key='orchestrator.workdir_maintenance'")
            end=time.monotonic()+13
            renewed=False
            while time.monotonic()<end and not future.done():
                current=f.sql("SELECT value_json->>'lock_until' FROM app_settings WHERE key='orchestrator.workdir_maintenance'")
                if current and current!=initial:
                    renewed=True
                    break
                time.sleep(.5)
            status,result=future.result(timeout=20)
            assert renewed and status==200 and result["deleted_dirs"]==1,(renewed,status,result)
        print("PASS long removal renews shared lease",flush=True)
        assert outputs[0] == outputs[1],outputs
        print("PASS Rust/C workdir cleanup parity",flush=True)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
