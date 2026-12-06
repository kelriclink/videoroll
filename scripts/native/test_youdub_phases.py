"""Isolated durable phase and cross-process lock regression tests."""
import fcntl
import multiprocessing as mp
import os
import sys
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest.mock import patch

import youdub_bridge as bridge

sys.path.insert(0, str(bridge.SOURCE))
from backend.app import database, pipeline


def lock_worker(task, phase, entered, release, results):
    try:
        with patch.object(bridge, "run_locked", side_effect=lambda *a, **kw: (
            entered.set(), release.wait(10)
        )):
            bridge.run(task, separation_only=phase=="separate", merge_only=phase=="merge")
        results.put("ok")
    except BlockingIOError:
        results.put("busy")
    except Exception as e:
        results.put(repr(e))


class PhaseTests(unittest.TestCase):
    def test_terminal_cache_removal_is_exact_and_idempotent(self):
        import sqlite3
        with tempfile.TemporaryDirectory() as directory, patch.object(bridge, "RUNTIME", Path(directory)):
            root=Path(directory)
            (root/"data").mkdir()
            task,other,job=map(str,(uuid.uuid4(),uuid.uuid4(),uuid.uuid4()))
            session=root/"workfolder/local"/("source__"+task)
            upload=root/"workfolder/_uploads"/task
            render=root/".videoroll-local-render-layout-v2"/job
            keep=root/"workfolder/local"/("source__"+other)
            for path in (session,upload,render,keep):
                path.mkdir(parents=True)
                (path/"audio.wav").write_bytes(b"x"*4096)
            with sqlite3.connect(root/"data/youdub.sqlite") as db:
                db.execute("CREATE TABLE tasks(id TEXT PRIMARY KEY,status TEXT,session_path TEXT)")
                db.executemany("INSERT INTO tasks VALUES(?,?,?)",[(task,"succeeded",str(session)),(other,"paused",str(keep))])
            self.assertFalse(bridge.cleanup_completed(other,job)["eligible"])
            self.assertTrue(render.exists())
            removed=bridge.cleanup_completed(task,job)
            self.assertEqual(removed["deleted_dirs"],3)
            self.assertGreater(removed["deleted_bytes"],0)
            self.assertTrue(keep.exists())
            self.assertEqual(bridge.cleanup_completed(task,job)["deleted_dirs"],0)
            with sqlite3.connect(root/"data/youdub.sqlite") as db:
                self.assertEqual(db.execute("SELECT count(*) FROM tasks").fetchone()[0],2)

    def test_terminal_cache_rejects_symlink_parent(self):
        import sqlite3
        with tempfile.TemporaryDirectory() as directory, patch.object(bridge,"RUNTIME",Path(directory)):
            root=Path(directory)
            (root/"data").mkdir()
            task,job=str(uuid.uuid4()),str(uuid.uuid4())
            external=root/"protected"
            external.mkdir()
            (external/"keep").write_text("protected")
            local=root/"workfolder/local"
            local.mkdir(parents=True)
            session=local/("source__"+task)
            session.symlink_to(external,target_is_directory=True)
            with sqlite3.connect(root/"data/youdub.sqlite") as db:
                db.execute("CREATE TABLE tasks(id TEXT PRIMARY KEY,status TEXT,session_path TEXT)")
                db.execute("INSERT INTO tasks VALUES(?,?,?)",(task,"succeeded",str(session)))
            with self.assertRaises(RuntimeError):
                bridge.cleanup_completed(task,job)
            self.assertEqual((external/"keep").read_text(),"protected")
    def test_stage_elapsed(self):
        from datetime import datetime, timezone
        start = "2026-12-05T10:00:00+00:00"
        end = "2026-12-05T10:01:15+00:00"
        self.assertEqual(bridge.stage_elapsed({"started_at":start,"completed_at":end,"status":"succeeded"}),75)
        self.assertEqual(bridge.stage_elapsed({"started_at":start,"status":"running"},datetime.fromisoformat(end)),75)
        self.assertIsNone(bridge.stage_elapsed({"started_at":start,"status":"paused"}))
        self.assertIsNone(bridge.stage_elapsed({"status":"skipped"}))

    def test_status_retries_busy_snapshot_without_recreating_task(self):
        import sqlite3
        with tempfile.TemporaryDirectory() as directory, patch.object(database, "DB_PATH", Path(directory)/"data/youdub.sqlite"), patch.object(bridge, "RUNTIME", Path(directory)):
            (Path(directory)/"data").mkdir()
            database.init_db()
            task = database.create_task("https://www.youtube.com/watch?v=abcdefghijk")
            real_connect = sqlite3.connect
            attempts = []
            def connect(*args, **kwargs):
                attempts.append(1)
                if len(attempts) <= 2:
                    raise sqlite3.OperationalError("database is locked")
                return real_connect(*args, **kwargs)
            with patch.object(bridge.sqlite3, "connect", side_effect=connect):
                self.assertEqual(bridge.status(task)["id"],task)
            self.assertEqual(len(attempts),3)
            with patch.object(bridge.sqlite3, "connect", side_effect=sqlite3.OperationalError("no such table")) as connect:
                with self.assertRaises(sqlite3.OperationalError):
                    bridge.status(task)
                self.assertEqual(connect.call_count,1)

    def test_write_retries_busy_and_preserves_completed_stages_on_recovery(self):
        import sqlite3
        with tempfile.TemporaryDirectory() as directory, patch.object(database, "DB_PATH", Path(directory)/"data/youdub.sqlite"), patch.object(bridge, "RUNTIME", Path(directory)), patch.dict(os.environ, {"VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL":"1"}), patch.object(bridge, "load_database", return_value=(None,database)), patch.object(bridge, "load_upstream", side_effect=AssertionError("recovery must not import inference")):
            (Path(directory)/"data").mkdir()
            database.init_db()
            create = database.create_task
            calls = []
            def busy_create(*args, **kwargs):
                calls.append(1)
                if len(calls) < 3:
                    raise sqlite3.OperationalError("database is locked")
                return create(*args, **kwargs)
            task = bridge.retry_sqlite_transaction(busy_create, "https://www.youtube.com/watch?v=abcdefghijk")
            self.assertEqual(len(calls), 3)
            database.update_task(task,status="running",current_stage="tts")
            database.update_stage(task,"separate",status="succeeded",progress=100)
            database.update_stage(task,"tts",status="running",progress=42)
            reset = database.reset_failed_for_resume
            resets = []
            def busy_reset(task_id):
                resets.append(task_id)
                if len(resets) == 1:
                    raise sqlite3.OperationalError("database table is locked")
                return reset(task_id)
            with patch.object(database,"reset_failed_for_resume",side_effect=busy_reset):
                recovered = bridge.recover(task)
            self.assertEqual(recovered["status"],"queued")
            self.assertEqual(len(resets),2)
            self.assertEqual({s["name"]:s["status"] for s in recovered["stages"]}["separate"],"succeeded")
            self.assertEqual({s["name"]:s["status"] for s in recovered["stages"]}["tts"],"pending")
            with patch.object(database,"create_task",side_effect=sqlite3.OperationalError("no such table")) as broken:
                with self.assertRaises(sqlite3.OperationalError):
                    bridge.retry_sqlite_transaction(broken,"test")
                self.assertEqual(broken.call_count,1)

    def test_durable_phase_boundary_and_resume(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(database,"DB_PATH",Path(directory)/"data/youdub.sqlite"), patch.object(bridge,"RUNTIME",Path(directory)), patch.dict(os.environ,{"VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL":"1"}), patch.object(bridge,"load_upstream",return_value=(None,database,pipeline)), patch.object(pipeline,"validate_runtime_device"), patch.object(pipeline,"device_plan_summary",return_value="test"), patch.object(pipeline.PipelineRunner,"log"), patch.object(pipeline.PipelineRunner,"_restore_cached_stage"):
            (Path(directory)/"data").mkdir()
            database.init_db()
            task=database.create_task("https://www.youtube.com/watch?v=abcdefghijk")
            stages=[]
            artifact=Path(directory)/"final.wav"
            artifact.write_bytes(b"x"*2048)
            def fake_stage(runner,stage):
                stages.append(stage)
                database.update_stage(task,stage,status="succeeded",progress=100)
                if stage=="merge_video":
                    runner.artifacts.final_video=artifact
            with patch.object(pipeline.PipelineRunner,"_run_stage",fake_stage):
                with self.assertRaisesRegex(RuntimeError,"completed separation receipt"):
                    bridge.run(task)
                first=bridge.run(task,separation_only=True)
                self.assertEqual(first["status"],"paused")
                self.assertEqual(stages,["download","separate"])
                # Reopening the DB and a new runner simulates a process handoff.
                with self.assertRaisesRegex(RuntimeError,"completed TTS receipt"):
                    bridge.run(task,merge_only=True)
                second=bridge.run(task)
                self.assertEqual(second["status"],"paused")
                self.assertEqual(stages[-1],"tts")
                self.assertNotIn("merge_audio",stages)
                third=bridge.run(task,merge_only=True)
                self.assertEqual(third["status"],"succeeded")
                self.assertEqual(stages.count("separate"),1)
                self.assertEqual(stages.count("tts"),1)
                self.assertEqual(stages.count("merge_audio"),1)

    def test_two_lanes_overlap_and_same_task_is_fenced(self):
        ctx=mp.get_context("fork")
        with tempfile.TemporaryDirectory() as directory, patch.object(bridge,"RUNTIME",Path(directory)), patch.dict(os.environ,{"VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL":"1"}):
            a,b,c,d=[str(uuid.uuid4()) for _ in range(4)]
            results=ctx.Queue()
            release=ctx.Event()
            entered=[ctx.Event() for _ in range(5)]
            jobs=[ctx.Process(target=lock_worker,args=(task,phase,event,release,results)) for task,phase,event in zip([a,b,a,c,d],["separate","tts","tts","separate","merge"],entered)]
            try:
                jobs[0].start()
                self.assertTrue(entered[0].wait(3))
                jobs[1].start()
                self.assertTrue(entered[1].wait(3),"Demucs and VoxCPM lanes did not overlap")
                jobs[2].start()
                jobs[2].join(3)
                self.assertFalse(jobs[2].is_alive())
                self.assertEqual(results.get(timeout=2),"busy")
                self.assertFalse(entered[2].is_set())
                jobs[3].start()
                self.assertFalse(entered[3].wait(.3),"two Demucs phases overlapped")
                jobs[4].start()
                self.assertTrue(entered[4].wait(3),"CPU merge was blocked by a GPU lane")
                with (Path(directory)/".native-pipeline.lock").open("a") as lock:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
                release.set()
                for j in (jobs[0],jobs[1],jobs[3],jobs[4]):
                    j.join(5)
                    self.assertEqual(j.exitcode,0)
                self.assertEqual([results.get(timeout=2) for _ in range(4)],["ok"]*4)
                self.assertTrue(entered[3].is_set())
            finally:
                release.set()
                for j in jobs:
                    if j.pid is not None:
                        if j.is_alive():j.terminate()
                        j.join(3)


if __name__=="__main__":
    unittest.main()
