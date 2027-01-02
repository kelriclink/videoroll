#!/usr/bin/env python3
"""C-only API, resident download, External Whisper and resident CPU render."""
from contextlib import contextmanager
import argparse
import hashlib
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
import signal
import subprocess
import threading

from download_worker import download_fixture, main, progress, worker as download_worker
from download_ordinary_claim_differential import seed
from dubbing_parallel import resident_once, video_digest
import source_recovery_differential as f
from auto_youtube_differential import call
from download_ordinary_reuse_differential import wait
from native_subtitle_lease_differential import setting, sql
from render_local_differential import media, receipt
from render_worker import expect, worker as render_worker
from subtitle_external_tick import TRANSCRIPT, Whisper, fixture, job, verify_request


@contextmanager
def resident(root, env, role, label=""):
    path = root / f"{role}{label}.log"
    with path.open("w+") as log, subprocess.Popen([str(f.C), role], env=env, stderr=log) as proc:
        try:
            yield proc
        except Exception as exc:
            exc.add_note(path.read_text())
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                status = proc.wait(timeout=12)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
                raise
            assert status == 0, path.read_text()


def run(root, db, port, proxy, *, dubbing=False):
    env, _ = download_fixture(root, db, proxy, "normal")
    raw = root / "with-audio.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:d=3",
                    "-f", "lavfi", "-i", "sine=frequency=440:duration=3", "-c:v", "libx264",
                    "-threads", "1", "-c:a", "aac", "-shortest", str(raw)], check=True, timeout=20)
    info = Path(env["INFO"])
    info.write_text(json.dumps({**json.loads(info.read_text()), "duration": 3}))
    env.update(MEDIA=str(raw), SUBTITLE_EXTERNAL_WHISPER_API_KEY="test-whisper-key")
    profile = {"translate_enabled": False, "asr_language": "en", "youtube_subtitle_mode": "off",
               "formats": ["srt", "ass"], "auto_publish": False, "auto_dub_p2": False,
               "burn_in": True, "video_crf": 20, "video_preset": "veryfast"}
    if dubbing:
        runtime = root / "mock-youdub-v2"
        runtime.mkdir()
        env.update(VIDEOROLL_C_ASR_VAD="0", VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),
                   VIDEOROLL_V2_YOUDUB_PYTHON="/usr/bin/python3",
                   VIDEOROLL_V2_YOUDUB_BRIDGE=str(f.ROOT / "backend/c/tests/mock_youdub_bridge.py"))
        profile.update(translate_enabled=True, translate_provider="mock", bilingual=True,
                       target_lang="zh", auto_dub_p2=True)
    setting("subtitle.auto_profile", profile)
    with ThreadingHTTPServer(("127.0.0.1", 0), Whisper) as asr:
        asr.requests, asr.replies, asr.on_request = [], [(200, TRANSCRIPT)], None
        setting("subtitle.asr", {"default_engine": "external-whisper", "default_model": "large-v3",
                                "external_whisper": {"base_url": f"http://127.0.0.1:{asr.server_port}/v1"}})
        thread = threading.Thread(target=asr.serve_forever, daemon=True)
        thread.start()
        try:
            payload = {"url": "https://youtu.be/0123456789A", "auto_publish": False}
            status, response = call(port, payload)
            assert status == 201 and not response["deduped"], (status, response)
            task = response["task_id"]
            flow, download = sql(f"SELECT workflow_id,id FROM vr2_jobs WHERE task_id='{task}' AND stage='download'").split("|")
            assert progress(port, task)["status"] == "queued"
            setting("workflow.global_pause", {"paused": False})
            with download_worker(env):
                wait(lambda: sql(f"SELECT state FROM vr2_jobs WHERE id='{download}'") == "succeeded")
            state = progress(port, task)
            assert state["status"] == "completed" and state["downloaded_bytes"] == raw.stat().st_size, state
            key, digest, size = sql(f"SELECT storage_key,sha256,size_bytes FROM assets "
                                    f"WHERE task_id='{task}' AND kind='video_raw'").split("|")
            assert digest == hashlib.sha256(raw.read_bytes()).hexdigest() and int(size) == raw.stat().st_size
            assert (root / key).read_bytes() == raw.read_bytes()
            subtitle = sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='subtitle' AND state='pending'")
            assert subtitle
            ids = task, flow, subtitle
            # Unsupported higher-priority tasks must remain pending and must
            # not hide this job beyond the first page.
            excluded = [fixture(root, raw, config={"subtitle": {"translate_enabled": True,
                                                               "translate_provider": "openai"}})
                        for _ in range(17)]
            sql("UPDATE tasks SET priority=900 WHERE id IN (" +
                ",".join(f"'{x[0]}'" for x in excluded) + ")")
            setting("workflow.global_pause", {"paused": True})
            with resident(root, env, "subtitle-worker"):
                assert job(ids)[:2] == ["pending", 0]
                assert not asr.requests
                setting("workflow.global_pause", {"paused": False})
                try:
                    wait(lambda: job(ids)[0] == "succeeded", seconds=25)
                except AssertionError as exc:
                    exc.add_note(f"subtitle job: {job(ids)!r}; provider requests: {len(asr.requests)}")
                    raise
            assert all(job(other)[:2] == ["pending", 0] for other in excluded)
            state, attempts, result, error = job(ids)
            assert (state, attempts, error) == ("succeeded", 1, None), (state, attempts, error)
            assert result["cues"] == 1 and result["no_speech"] is False, result
            assert "This is a test." in (root / result["srt_key"]).read_text()
            assert (root / result["ass_key"]).is_file()
            assert len(asr.requests) == 1
            verify_request(asr.requests[0], True)

            render = sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='render' AND state='pending'")
            entry = {"root": root, "ids": ids, "render": render}
            if dubbing:
                # Stop the actual resident between leases. P1 has not started yet.
                resident_once(env)
                assert sql(f"SELECT state='pending' AND attempts=0 AND result->'local_render_ready'='true' "
                           f"FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='dubbing'") == 't'
            with render_worker(root, env) as proc:
                expect(proc, entry, "succeeded")
            rendered, final = receipt(entry, "publish" if dubbing else "dubbing")
            assert rendered["storage_key"] != key
            source_media, final_media = media(raw), media(final)
            assert source_media[1] != final_media[1], "subtitles were not burned into the video"
            assert source_media[2] == final_media[2], "render changed the decoded audio"
            if dubbing:
                resident_once(env)
                p2 = root / sql(f"SELECT storage_key FROM assets WHERE task_id='{task}' AND kind='video_dubbed'")
                assert video_digest(final) == video_digest(p2) and media(p2)[2] != final_media[2]
                assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{flow}'") == 'publish'
                assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='publish'") == '1'
                assert len(list(runtime.glob('*.json'))) == 1
                print('PASS C resident YouDub before P1, restart, packet-identical P2 video and replaced audio', flush=True)
            assert call(port, payload) == (200, {"task_id": task, "source_id": "0123456789A",
                                                "pipeline_job_id": None, "deduped": True})
            stages = "download,dubbing,render,subtitle" if dubbing else "download,render,subtitle"
            assert sql(f"SELECT string_agg(stage,',' ORDER BY stage) FROM vr2_jobs WHERE workflow_id='{flow}' "
                       "AND state='succeeded' AND attempts=1") == stages
            assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' AND kind='job.succeeded'") == ("4" if dubbing else "3")
            assert sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "0"
            print("PASS C API -> resident download -> resident subtitle -> SRT/ASS -> resident CPU render", flush=True)
            print("PASS resident subtitle skips unsupported higher-priority jobs across pages", flush=True)
            if not dubbing:
                try:
                    with resident(root, dict(env, VIDEOROLL_V2_C_DUBBING_SKIP_ONLY="true"), "dubbing-worker"):
                        wait(lambda: sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{flow}'") == "publish", seconds=8)
                except AssertionError as exc:
                    exc.add_note(sql(f"SELECT configuration FROM vr2_workflows WHERE id='{flow}'"))
                    exc.add_note(sql(f"SELECT to_jsonb(j) FROM operation_inbox j WHERE workflow_id='{flow}' AND stage IN ('dubbing','render')"))
                    raise
            env.update(VIDEOROLL_V2_STANDALONE="true", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",
                       VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER="true", VIDEOROLL_V2_C_OUTBOX_WORKER="true")
            if dubbing:
                with resident(root, env, "publish-worker"):
                    wait(lambda: sql(f"SELECT state FROM vr2_workflows WHERE id='{flow}'") == "succeeded", seconds=15)
            else:
                verify_publish_process(root, env, flow)
            assert sql(f"SELECT status FROM tasks WHERE id='{task}'") == "rendered"
            assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{flow}' AND state='succeeded' AND attempts=1") == "6"
            assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{flow}' AND kind='workflow.succeeded'") == "1"
            assert sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "0"
            assert json.loads(sql(f"SELECT jsonb_object_agg(stage,result) FROM vr2_jobs WHERE workflow_id='{flow}' "
                                  "AND stage IN ('publish','cleanup')")) == {
                "publish": {"skipped": "automatic publishing has no enabled platform targets"},
                "cleanup": {"skipped": "no verified completed publishing batch; retain the video for review"},
            }
            assert media(final) == final_media and (not dubbing or video_digest(p2) == video_digest(final))
            print("PASS all six stages, identical skip receipts, rendered not published, retained media", flush=True)
        finally:
            asr.shutdown()
            thread.join()


def verify_publish_process(root, env, flow):
    role = "publish-worker"
    setting("workflow.global_pause", {"paused": True})

    def item(cfg, **options):
        task, workflow, publish = seed(cfg=cfg, task_state="rendered", stage="publish",
                                       workflow_stage="publish", **options)
        parent = options.get('workflow_generation', 1)
        sql(f"UPDATE operation_inbox SET operation_key='vr2:{workflow}:publish:{options.get('generation', 1)}' "
            f"WHERE id='{publish}'; INSERT INTO operation_inbox(id,operation_key,status,request_json,"
            f"workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine) "
            f"SELECT gen_random_uuid(),'vr2:{workflow}:'||stage||':{parent}','succeeded','{{}}','{workflow}',"
            f"'{task}',stage,{parent},1,1,'rust-v2' FROM (VALUES ('render'),('dubbing')) x(stage)")
        return workflow

    negative = [item({"auto_publish": True, "auto_publish_platforms": ["bilibili"]}),
                item({"auto_publish": False, "after_render_publish": {}}),
                item({"auto_publish": False, "historical_adoption": True}),
                item({"auto_publish": False, "auto_publish_platforms": {"bilibili": True}}),
                item({"auto_publish": False, "auto_publish_platforms": ["unknown"]}),
                item({"auto_publish": False}, workflow_generation=2),
                item({"auto_publish": False}, attempts=1)]
    sql(f"UPDATE operation_inbox SET result_json='{{\"status\":\"unknown\"}}' "
        f"WHERE workflow_id='{negative[-1]}' AND stage='publish'")
    ids = ','.join(f"'{w}'" for w in negative)

    def untouched():
        return sql(f"SELECT jsonb_build_object("
                   f"'workflows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w WHERE id IN ({ids})),"
                   f"'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j WHERE workflow_id IN ({ids})),"
                   f"'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e WHERE workflow_id IN ({ids})),"
                   f"'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY t.id) FROM tasks t JOIN vr2_workflows w "
                   f"ON w.task_id=t.id WHERE w.id IN ({ids})))")

    protected = untouched()
    sql(f"ALTER TABLE workflow_events ADD CONSTRAINT fixture_publish_reject CHECK "
        f"(workflow_id<>'{flow}' OR kind<>'job.succeeded') NOT VALID")
    with resident(root, env, role, "-a") as a, resident(root, env, role, "-b") as b:
        statement = ("SELECT count(*) FROM pg_stat_activity WHERE "
                     "application_name='videoroll-c-backend' AND query='COMMIT'")
        wait(lambda: sql(statement) == "2", seconds=8)
        assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{flow}'") == "publish"
        setting("workflow.global_pause", {"paused": False})
        wait(lambda: all("iteration failed" in (root / f"{role}-{label}.log").read_text()
                         for label in ("a", "b")), seconds=15)
        assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{flow}'") == "publish"
        assert sql(f"SELECT state,attempts FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='publish'") == "pending|0"
        assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='cleanup'") == "0"
        assert sql(f"SELECT count(*) FROM workflow_events e JOIN vr2_jobs j ON j.id=e.job_id "
                   f"WHERE j.workflow_id='{flow}' AND j.stage='publish'") == "0"
        sql("ALTER TABLE workflow_events DROP CONSTRAINT fixture_publish_reject")
        wait(lambda: sql(f"SELECT state FROM vr2_workflows WHERE id='{flow}'") == "succeeded", seconds=15)
        assert sql(f"SELECT count(*) FROM workflow_events e JOIN vr2_jobs j ON j.id=e.job_id "
                   f"WHERE j.workflow_id='{flow}' AND j.stage='publish'") == "2"
        setting("subtitle.auto_profile", {"auto_publish": True, "auto_publish_platforms": ["bilibili"]})
        explicit = item({"auto_publish": False})
        wait(lambda: sql(f"SELECT state FROM vr2_workflows WHERE id='{explicit}'") == "succeeded", seconds=15)
        assert untouched() == protected
        b.send_signal(signal.SIGINT)
        assert b.wait(timeout=5) == 0
        a.terminate()
        assert a.wait(timeout=5) == 0
    print("PASS publish pause, competing processes, atomic failure/retry and both stop signals", flush=True)
    print("PASS publish policy overrides, enabled/manual/historical/malformed/stale/unknown untouched", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dubbing", action="store_true", help="also run two resident YouDub leases with the mock bridge")
    args = parser.parse_args()
    main(lambda *fixture_args: run(*fixture_args, dubbing=args.dubbing))
