#!/usr/bin/env python3
"""Launch unmodified YouDub PipelineRunner on VideoRoll local video + SRT.

Copies the vendored upstream backend into a persistent runtime directory,
keeping YouDub's own DB, stage checkpoints, audio files and models intact.
Does not implement any replacement TTS or alignment algorithm.
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import socket
import socketserver
from pathlib import Path
from contextlib import contextmanager
import shutil
import sqlite3
import sys
import time
import uuid
from urllib.parse import quote

SOURCE = Path(__file__).resolve().parents[2] / "vendor" / "youdub_webui"
RUNTIME = Path(os.getenv("VIDEOROLL_YOUDUB_RUNTIME", "/DATA/youdub-runtime")).resolve()


def upstream_version() -> str:
    names = ("backend/app/pipeline.py", "backend/app/adapters/voxcpm.py",
             "backend/app/adapters/demucs.py", "backend/app/adapters/audio.py",
             "backend/app/database.py", "backend/app/stage_reset.py",
             "backend/app/adapters/ffmpeg.py", "backend/app/adapters/local_video.py",
             "submodule/demucs/demucs/api.py", "submodule/demucs/demucs/apply.py")
    digest = hashlib.sha256()
    for name in names:
        digest.update(name.encode())
        digest.update((SOURCE / name).read_bytes())
    for name in ("gpu_cooperative.py","voxcpm_batch.py","demucs_ensemble.py"):
        digest.update(name.encode())
        digest.update(Path(__file__).with_name(name).read_bytes())
    return digest.hexdigest()


def parallel_phases() -> bool:
    return (os.getenv("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL") == "1"
            and os.getenv("VIDEOROLL_V2_DUBBING_BACKEND") != "index-echo")


@contextmanager
def task_guard(task_id: str):
    # Shared mode excludes all legacy whole-pipeline executions. A second,
    # exclusive per-task lock fences recovery against the exact live task.
    task_id = str(uuid.UUID(task_id))
    with (RUNTIME / ".native-pipeline.lock").open("a") as outer:
        fcntl.flock(outer, (fcntl.LOCK_SH if parallel_phases() else fcntl.LOCK_EX) | fcntl.LOCK_NB)
        if not parallel_phases():
            yield
            return
        folder = RUNTIME / ".native-task-locks"
        folder.mkdir(mode=0o700, exist_ok=True)
        with (folder / f"{task_id}.lock").open("a") as own:
            fcntl.flock(own, fcntl.LOCK_EX | fcntl.LOCK_NB)
            yield


def prepare() -> dict:
    """Serialize runtime preparation; never update live backend code."""
    RUNTIME.mkdir(parents=True, exist_ok=True)
    with (RUNTIME / ".native-prepare.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        version_file = RUNTIME / ".source_sha256"
        if version_file.is_file() and version_file.read_text().strip() == upstream_version() and (RUNTIME / "data/youdub.sqlite").is_file():
            return _prepare_locked()
        with (RUNTIME / ".native-pipeline.lock").open("a") as pipeline_lock:
            fcntl.flock(pipeline_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return _prepare_locked()


def _prepare_locked() -> dict:
    """Stage upstream code, but never replace live tasks or their outputs."""
    version_file = RUNTIME / ".source_sha256"
    version = upstream_version()
    db_path = RUNTIME / "data" / "youdub.sqlite"
    fresh = not db_path.is_file()
    unfinished = 0
    if not fresh:
        with sqlite3.connect(db_path) as db:
            tables = {row[0] for row in db.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
            )}
            fresh = not tables
            if not fresh:
                if "tasks" not in tables:
                    raise RuntimeError("YouDub database is not a recognized runtime")
                unfinished = db.execute(
                    "SELECT count(*) FROM tasks WHERE status IN ('running','queued')"
                ).fetchone()[0]
    if version_file.is_file() and version_file.read_text().strip() == version:
        if fresh:
            load_upstream(initialize_db=True)
        return {"runtime": str(RUNTIME), "version": version, "changed": False}
    if unfinished:
        raise RuntimeError(f"Refusing to update YouDub with {unfinished} active tasks")
    RUNTIME.mkdir(parents=True, exist_ok=True)
    for rel in ("backend", "submodule/demucs/demucs", "submodule/demucs/conf"):
        incoming = RUNTIME / (".incoming-" + rel.replace("/", "-"))
        if incoming.exists():
            shutil.rmtree(incoming)
        shutil.copytree(SOURCE / rel, incoming)
        target = RUNTIME / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        previous = RUNTIME / (".previous-" + rel.replace("/", "-"))
        if previous.exists():
            shutil.rmtree(previous)
        if target.exists():
            target.rename(previous)
        incoming.rename(target)
        if previous.exists():
            shutil.rmtree(previous)
    shutil.copyfile(SOURCE / "LICENSE", RUNTIME / "LICENSE")
    if fresh:
        load_upstream(initialize_db=True)
    version_file.write_text(version + "\n")
    return {"runtime": str(RUNTIME), "version": version, "changed": True}


def load_upstream(*, initialize_db: bool = False):
    """Load the runtime without DDL for status and resume operations.

    Schema initialization writes SQLite even when tables already exist. Doing
    this on every 5s status poll contends with YouDub pipeline's real writes.
    Only creating a new task may initialize the existing schema.
    """
    if not (RUNTIME / "backend/app/pipeline.py").is_file():
        raise RuntimeError("Run --prepare first")
    sys.path.insert(0, str(RUNTIME))
    os.environ.setdefault("WORKFOLDER", str(RUNTIME / "workfolder"))
    os.environ.setdefault("MODEL_CACHE_DIR", str(RUNTIME / "models"))
    from backend.app import config, database, pipeline
    from voxcpm_batch import install
    install(RUNTIME)
    config.ensure_runtime_dirs()
    if initialize_db:
        database.init_db()
    return config, database, pipeline


def create(video: Path, srt: Path, *, direction: str = "en-zh",
           task_id: str | None = None, audio_only: bool = False) -> dict:
    if direction not in ("en-zh", "ja-zh", "zh-en"):
        raise ValueError("Unsupported YouDub language direction")
    if not video.is_file() or video.stat().st_size < 1024 or not srt.is_file():
        raise ValueError("Missing or empty video/SRT")
    config, database, _ = load_upstream(initialize_db=True)
    from backend.app.adapters.local_video import uploaded_video_dir
    from backend.app.adapters.local_subtitles import uploaded_subtitle_dir, parse_srt
    from backend.app.youtube import LOCAL_UPLOAD_DIRECTIONS
    if direction not in LOCAL_UPLOAD_DIRECTIONS:
        raise ValueError("Unsupported upstream local direction")
    cues = parse_srt(srt.read_text(encoding="utf-8-sig"))
    task_id = str(uuid.UUID(task_id)) if task_id else str(uuid.uuid4())
    if database.get_task(task_id):
        raise RuntimeError("YouDub task already exists; use --run/--status")
    target_video = uploaded_video_dir(config.WORKFOLDER, task_id) / "source.mp4"
    target_srt = uploaded_subtitle_dir(config.WORKFOLDER, task_id) / "translated.srt"
    target_video.parent.mkdir(parents=True, exist_ok=True)
    target_srt.parent.mkdir(parents=True, exist_ok=True)
    # Upstream runtime_security rejects files with multiple hard links.
    # Make an independent snapshot even when VideoRoll storage shares a disk.
    shutil.copyfile(video, target_video)
    shutil.copyfile(srt, target_srt)
    # Set only before creating a new upstream task. Never change an existing
    # task's pipeline, including a resumed full-video job.
    marker = target_video.parent.parent / "audio_only.flag"
    if audio_only:
        marker.touch()
    else:
        marker.unlink(missing_ok=True)
    url = f"local://upload/{task_id}?direction={direction}&filename={quote(video.name)}"
    database.create_task(url, task_id=task_id, output_mode="both", execution_mode="auto")
    database.update_task(task_id, title=video.stem)
    return {"id": task_id, "status": "queued", "segments": len(cues)}


def status(task_id: str) -> dict:
    task_id = str(uuid.UUID(task_id))
    # Read only the durable DTO. No torch, librosa, adapters, schema DDL,
    # permission repair or model initialization on a progress poll.
    db_path = RUNTIME / "data/youdub.sqlite"
    uri = "file:" + quote(str(db_path), safe="/") + "?mode=ro"
    conn = sqlite3.connect(uri, uri=True, timeout=0.5)
    try:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN")
        row = conn.execute("SELECT id,status,current_stage,session_path,final_video_path,error_message FROM tasks WHERE id=?", (task_id,)).fetchone()
        if row is None:
            raise LookupError(f"Unknown YouDub task {task_id}")
        task = dict(row)
        task["stages"] = [dict(r) for r in conn.execute(
            "SELECT name,status,progress,error_message,last_message,started_at,completed_at FROM task_stages WHERE task_id=? ORDER BY CASE name WHEN 'download' THEN 1 WHEN 'separate' THEN 2 WHEN 'asr' THEN 3 WHEN 'asr_fix' THEN 4 WHEN 'translate' THEN 5 WHEN 'split_audio' THEN 6 WHEN 'tts' THEN 7 WHEN 'merge_audio' THEN 8 WHEN 'merge_video' THEN 9 ELSE 99 END", (task_id,))]
    finally:
        conn.close()
    result = {
        "id": task_id, "status": task["status"],
        "current_stage": task.get("current_stage"),
        "stages": [{"name": entry["name"], "status": entry["status"],
                    "progress": entry.get("progress"),
                    "message": entry.get("last_message"),
                    "started_at": entry.get("started_at"),
                    "completed_at": entry.get("completed_at"),
                    "error": entry.get("error_message")}
                   for entry in task["stages"]],
        "output_video": task.get("final_video_path"),
        "error": task.get("error_message"),
    }
    # Read the actual upstream per-task metadata, not today's configuration.
    if task["status"] == "succeeded" and task.get("session_path"):
        session = Path(task["session_path"])
        info = session / "metadata" / "local_info.json"
        if info.is_file() and json.loads(info.read_text(encoding="utf-8")).get("audio_only") is True:
            result["audio_only"] = True
            result["mixed_audio"] = str(session / "tmp" / "audio_mixed.m4a")
            result["voice_audio"] = str(session / "tmp" / "audio_dubbing.wav")
            result["aligned_srt"] = str(session / "metadata" / "subtitles.zh.srt")
    return result


def run(task_id: str, *, separation_only: bool = False, merge_only: bool = False) -> dict:
    if separation_only and merge_only:
        raise ValueError("Conflicting phase selection")
    if (separation_only or merge_only) and not parallel_phases():
        raise RuntimeError("Independent phases require parallel phase mode")
    with task_guard(task_id):
        if not parallel_phases():
            return run_locked(task_id)
        # A separate execution lock remains held even if a Rust controller
        # dies before its child process has stopped.
        lane = "demucs" if separation_only else "merge" if merge_only else "voxcpm"
        with (RUNTIME / f".native-{lane}-execution.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            return run_locked(task_id, separation_only=separation_only, merge_only=merge_only)


def run_locked(task_id: str, *, separation_only: bool = False, merge_only: bool = False) -> dict:
    _, _, pipeline = load_upstream()
    current = status(task_id)
    if current["status"] not in ("queued", "paused"):
        raise RuntimeError(f"Cannot start {current['status']} YouDub task")
    if parallel_phases() and not separation_only and not any(
        s["name"] == "separate" and s["status"] in ("succeeded", "skipped")
        for s in current["stages"]
    ):
        raise RuntimeError("VoxCPM phase requires a completed separation receipt")
    if merge_only and not any(
        s["name"] == "tts" and s["status"] in ("succeeded", "skipped")
        for s in current["stages"]
    ):
        raise RuntimeError("Merge phase requires a completed TTS receipt")
    runner = pipeline.PipelineRunner(str(uuid.UUID(task_id)))
    boundary = "separate" if separation_only else "tts" if parallel_phases() and not merge_only else None
    if boundary is None:
        runner.run()
    else:
        runner.run(stop_after=boundary)
    result = status(task_id)
    if boundary:
        if result["status"] != "paused" or not any(
            s["name"] == boundary and s["status"] in ("succeeded", "skipped")
            for s in result["stages"]
        ):
            raise RuntimeError(f"{boundary} phase did not reach durable boundary: {result['error']}")
        return result
    if result["status"] != "succeeded":
        raise RuntimeError(f"YouDub {result['status']}: {result['error']}")
    output = Path(result["output_video"])
    if not output.is_file() or output.stat().st_size < 1024:
        raise RuntimeError("YouDub did not produce a valid output artifact")
    return result


def resume(task_id: str) -> dict:
    _, database, _ = load_upstream()
    prior = status(task_id)
    if prior['status'] != 'failed':
        raise RuntimeError('Only failed YouDub tasks can resume')
    # This is YouDub's own native stage-resume routine: completed stages and
    # valid generated WAVs remain untouched.
    database.reset_failed_for_resume(str(uuid.UUID(task_id)))
    return status(task_id)


def interrupt(task_id: str) -> dict:
    _, database, _ = load_upstream()
    prior = status(task_id)
    if prior['status'] not in ('running', 'queued'):
        raise RuntimeError('Only unfinished native jobs can be marked interrupted')
    # Caller must terminate and wait for PipelineRunner process first; this
    # only reconciles its native stage DB for upstream resume support.
    task_id = str(uuid.UUID(task_id))
    current = prior.get('current_stage')
    if current:
        database.update_stage(task_id, current, status='failed',
                              error_message='Interrupted by VideoRoll controller')
    database.update_task(task_id, status='failed',
                         error_message='Interrupted by VideoRoll controller')
    return status(task_id)


def recover(task_id: str) -> dict:
    # Rust already owns the GPU admission lock and its fenced job lease.
    # Never rewrite a running pipeline's state while native execution exists.
    with task_guard(task_id):
        # The exact task lock is sufficient in phase mode. Pinging a
        # resident serving another task would incorrectly block recovery.
        if not parallel_phases() and RESIDENT_SOCKET.exists():
            # The resident server is single threaded: a ping reply establishes
            # that it is idle, including compatibility with pre-lock versions.
            try:
                resident_request("ping", timeout=2)
            except (ConnectionRefusedError, FileNotFoundError):
                # A service restart can leave its Unix socket behind. Never
                # interpret a timeout (busy resident) as a dead runner.
                pid_file = RUNTIME / "voxcpm-resident.pid"
                if pid_file.exists():
                    pid = int(pid_file.read_text().strip())
                    if pid < 2 or Path(f"/proc/{pid}").exists():
                        raise RuntimeError("Resident process still exists; recovery deferred")
        prior = status(task_id)
        if prior["status"] == "running":
            interrupt(task_id)
            return resume(task_id)
        if prior["status"] == "failed":
            return resume(task_id)
        return prior


RESIDENT_SOCKET = RUNTIME / "voxcpm-resident.sock"


def resident_request(command: str, task_id: str | None = None, *, timeout: float = 3) -> dict:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as channel:
        channel.settimeout(timeout)
        channel.connect(str(RESIDENT_SOCKET))
        channel.sendall((json.dumps({"command": command, "task_id": task_id}) + "\n").encode())
        if command == "run":
            channel.settimeout(None)  # whole videos may take hours
        body = bytearray()
        while not body.endswith(b"\n"):
            chunk = channel.recv(65536)
            if not chunk:
                raise RuntimeError("Resident VoxCPM2 process disconnected")
            body.extend(chunk)
            if len(body) > 1_000_000:
                raise RuntimeError("Resident VoxCPM2 response exceeded limit")
        result = json.loads(body.decode())
        if not result.get("ok"):
            raise RuntimeError(str(result.get("error") or "Resident inference failed"))
        return result.get("result") or {}


def serve_resident() -> None:
    """Reuse upstream VoxCPM2 _MODEL across consecutive, serialized jobs.

    A single-process Unix socket eliminates extra GPU copies. YouDub itself
    remains untouched; opt out of its end-of-stage model eviction only inside
    this dedicated residency process.
    """
    import gc
    from backend.app.adapters import voxcpm
    from backend.app import gpu_memory
    import torch

    config, database, pipeline = load_upstream()
    # Preserve ONLY VoxCPM across tasks. Other YouDub models continue to
    # honor upstream's normal stage cleanup to minimize GPU pressure.
    original_stage_release = gpu_memory.release_stage_memory
    def _release_nonresident_stage(stage: str):
        if stage == "tts":
            return None
        return original_stage_release(stage)
    gpu_memory.release_stage_memory = _release_nonresident_stage
    def _release_nonresident_task():
        return gpu_memory._release_memory(
            "resident task finally", (("backend.app.adapters.whisper_asr", "Whisper"),),
        )
    gpu_memory.release_task_memory = _release_nonresident_task
    from gpu_cooperative import torch_dubbing_unit
    with torch_dubbing_unit(RUNTIME):
        voxcpm._load_model()  # real GPU residency; startup fails on OOM
    if RESIDENT_SOCKET.exists():
        try:
            resident_request("ping", timeout=0.5)
        except (OSError, RuntimeError, ValueError):
            RESIDENT_SOCKET.unlink(missing_ok=True)
        else:
            raise RuntimeError("Resident VoxCPM2 already serving")

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            try:
                message = json.loads(self.rfile.readline(8192))
                action = message.get("command")
                if action == "ping":
                    result = {"gpu_loaded": voxcpm._MODEL is not None, "pid": os.getpid()}
                elif action == "run":
                    result = run(str(uuid.UUID(message["task_id"])))
                    # Clear temporary Torch allocations but retain the model.
                    gc.collect()
                    torch.cuda.empty_cache()
                else:
                    raise ValueError("unsupported resident action")
                self.wfile.write((json.dumps({"ok": True, "result": result}) + "\n").encode())
            except BaseException as exc:
                self.wfile.write((json.dumps({"ok": False, "error": f"{type(exc).__name__}: {exc}"}) + "\n").encode())

    class Server(socketserver.UnixStreamServer):
        allow_reuse_address = False

    try:
        with Server(str(RESIDENT_SOCKET), Handler) as server:
            os.chmod(RESIDENT_SOCKET, 0o600)
            print(json.dumps({"status": "resident_ready", "pid": os.getpid()}), flush=True)
            server.serve_forever(poll_interval=1)
    finally:
        RESIDENT_SOCKET.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    for value in ("prepare", "create", "run", "run-separate", "run-merge", "status", "resume", "interrupt", "recover", "serve"):
        mode.add_argument("--" + value, action="store_true")
    parser.add_argument("--audio-only", action="store_true")
    parser.add_argument("--video", type=Path)
    parser.add_argument("--srt", type=Path)
    parser.add_argument("--direction", default="en-zh")
    parser.add_argument("--task-id")
    a = parser.parse_args()
    if a.serve:
        load_upstream()  # configure module paths before importing VoxCPM
        serve_resident()
        return
    if a.prepare:
        result = prepare()
    elif a.create:
        if not a.video or not a.srt:
            parser.error("--create requires --video and --srt")
        result = create(a.video.resolve(), a.srt.resolve(),
                        direction=a.direction, task_id=a.task_id, audio_only=a.audio_only)
    elif a.status:
        try:
            result = status(a.task_id)
        except LookupError as exc:
            # Preserve the original Python caller's exception contract.
            # Only the Rust adapter explicitly opts into the typed exit code.
            if os.getenv("VIDEOROLL_YOUDUB_STATUS_PROTOCOL") != "2" or str(exc) != f"Unknown YouDub task {str(uuid.UUID(a.task_id))}":
                raise
            print("VIDEOROLL_YOUDUB_TASK_NOT_FOUND", file=sys.stderr)
            raise SystemExit(44) from None
    elif a.resume:
        result = resume(a.task_id)
    elif a.interrupt:
        result = interrupt(a.task_id)
    elif a.recover:
        result = recover(a.task_id)
    elif a.run_separate:
        result = run(a.task_id, separation_only=True)
    elif a.run_merge:
        result = run(a.task_id, merge_only=True)
    else:
        if os.getenv("VIDEOROLL_YOUDUB_RESIDENT", "0") == "1":
            result = resident_request("run", a.task_id, timeout=3)
        else:
            result = run(a.task_id)
    print(json.dumps(result, ensure_ascii=False, default=str), flush=True)


if __name__ == "__main__":
    main()
