#!/usr/bin/env python3
"""Launch unmodified YouDub PipelineRunner on VideoRoll local video + SRT.

Copies the vendored upstream backend into a persistent runtime directory,
keeping YouDub's own DB, stage checkpoints, audio files and models intact.
Does not implement any replacement TTS or alignment algorithm.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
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
# Keep Hugging Face remote-code modules inside the service-owned runtime.
# The default $HOME cache may be root-owned after administrative diagnostics.
os.environ.setdefault("HF_MODULES_CACHE", str(RUNTIME / ".hf-modules"))


class GPUNotReady(RuntimeError):
    """Transient CUDA device failure; not a model or task failure."""


def cuda_device_error(message: object) -> bool:
    text = str(message)
    # Legacy upstream persists str(exc) without an error type. Recognize only
    # its explicit device failure, never a missing CUDA build or model OOM.
    if " is configured, but CUDA is not available in the current PyTorch runtime." in text:
        setting = text.split(" is configured", 1)[0]
        return (setting.startswith(("DEVICE=cuda", "DEMUCS_DEVICE=cuda", "WHISPER_DEVICE=cuda"))
                and "torch.version.cuda=None" not in text)
    return text.startswith((
        "YouDub resident requires a ready CUDA device",
        "MOSS TTS requires a ready CUDA device",
        "CUDA initialization: CUDA unknown error",
        "CUDA driver initialization failed",
        "CUDA error: initialization error",
        "CUDA error: unknown error",
        "CUDA error: system not yet initialized",
        "No CUDA GPUs are available",
    ))


def require_cuda_compute(torch, device="cuda") -> None:
    # A CPU-only build is a deployment error, not a transient driver fault.
    if not torch.version.cuda:
        raise RuntimeError("YouDub requires a CUDA-enabled PyTorch build")
    # Use the inference process's own CUDA context, not merely NVML.
    try:
        if not torch.cuda.is_available():
            raise GPUNotReady("CUDA device unavailable")
        value = torch.ones(1, device=device)
        if (value + 1).item() != 2:
            raise GPUNotReady("CUDA compute probe returned an invalid value")
        torch.cuda.synchronize(device)
    except RuntimeError as exc:
        if isinstance(exc, GPUNotReady):
            raise
        if cuda_device_error(exc):
            raise GPUNotReady(str(exc)) from exc
        # OOM, incompatible kernels and programming errors are not hidden.
        raise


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
    for name in ("gpu_cooperative.py","voxcpm_batch.py","moss_tts_batch.py","moss_fp16_cache.py","demucs_ensemble.py"):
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


def _vendor_tree_matches_runtime() -> bool:
    """Allow a helper-only version change without rewriting resumable tasks."""
    def snapshot(root: Path):
        if not root.is_dir() or root.is_symlink():
            return None
        files = {}
        for folder, dirs, names in os.walk(root, followlinks=False):
            base = Path(folder)
            dirs[:] = [name for name in dirs if name != "__pycache__"]
            if any((base / name).is_symlink() for name in dirs):
                return None
            for name in names:
                if name.endswith((".pyc", ".pyo")):
                    continue
                path = base / name
                if path.is_symlink() or not path.is_file():
                    return None
                files[str(path.relative_to(root))] = hashlib.sha256(path.read_bytes()).digest()
        return files

    for rel in ("backend", "submodule/demucs/demucs", "submodule/demucs/conf"):
        expected = snapshot(SOURCE / rel)
        if expected is None or expected != snapshot(RUNTIME / rel):
            return False
    source_license, runtime_license = SOURCE / "LICENSE", RUNTIME / "LICENSE"
    return (source_license.is_file() and runtime_license.is_file()
            and not source_license.is_symlink() and not runtime_license.is_symlink()
            and source_license.read_bytes() == runtime_license.read_bytes())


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
            load_database(initialize_db=True)
        return {"runtime": str(RUNTIME), "version": version, "changed": False}
    if unfinished:
        # Called under the exclusive pipeline guard on a version mismatch.
        # Helpers live in the release, not in the copied backend tree. If
        # the vendored files are byte-identical, preserve the entire runtime
        # and only update the marker; otherwise fail closed as before.
        if not _vendor_tree_matches_runtime():
            raise RuntimeError(f"Refusing to update YouDub with {unfinished} active tasks")
        temp_version = version_file.with_name(f".source_sha256.{uuid.uuid4().hex}.tmp")
        try:
            temp_version.write_text(version + "\n")
            os.replace(temp_version, version_file)
        finally:
            temp_version.unlink(missing_ok=True)
        return {"runtime": str(RUNTIME), "version": version, "changed": True, "helper_only": True}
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
    # Schema initialization is a preparation responsibility, not part of
    # each concurrent task creation. This also applies upstream migrations.
    load_database(initialize_db=True)
    version_file.write_text(version + "\n")
    return {"runtime": str(RUNTIME), "version": version, "changed": True}


def sqlite_busy(exc: BaseException) -> bool:
    if not isinstance(exc, sqlite3.OperationalError):
        return False
    code = getattr(exc, "sqlite_errorcode", None)
    return (isinstance(code, int) and (code & 255) in (sqlite3.SQLITE_BUSY, sqlite3.SQLITE_LOCKED)) or (
        "database is locked" in str(exc).lower() or "database table is locked" in str(exc).lower()
    )


def retry_sqlite_transaction(operation, *args, **kwargs):
    """Reopen and retry a complete database operation, not a partial write.

    The upstream connection has a 5-second busy timeout; three attempts
    remain bounded. Non-lock failures are never retried.
    """
    for attempt in range(3):
        try:
            return operation(*args, **kwargs)
        except sqlite3.OperationalError as exc:
            if not sqlite_busy(exc) or attempt == 2:
                raise
            print(f"YouDub SQLite transaction busy retry={attempt+1}", file=sys.stderr, flush=True)
            time.sleep(0.2 * (2 ** attempt))


def load_database(*, initialize_db: bool = False):
    """Control operations must not import the inference pipeline or TTS."""

    if not (RUNTIME / "backend/app/pipeline.py").is_file():
        raise RuntimeError("Run --prepare first")
    Path(os.environ["HF_MODULES_CACHE"]).mkdir(parents=True, mode=0o700, exist_ok=True)
    sys.path.insert(0, str(RUNTIME))
    os.environ.setdefault("WORKFOLDER", str(RUNTIME / "workfolder"))
    os.environ.setdefault("MODEL_CACHE_DIR", str(RUNTIME / "models"))
    from backend.app import config, database
    config.ensure_runtime_dirs()
    if initialize_db:
        retry_sqlite_transaction(database.init_db)
    return config, database


def load_upstream(*, initialize_db: bool = False):
    config, database = load_database(initialize_db=initialize_db)
    from backend.app import pipeline
    from voxcpm_batch import install
    install(RUNTIME)
    from moss_tts_batch import install as install_moss
    install_moss(RUNTIME)
    return config, database, pipeline


def task_tts_provider(task_id: str) -> str:
    task_id = str(uuid.UUID(task_id))
    pin = RUNTIME / ".videoroll-source-pins" / f"{task_id}.json"
    if not pin.is_file():
        # Historical tasks created before provider pinning are VoxCPM2 tasks.
        return "voxcpm2"
    try:
        value = json.loads(pin.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"Invalid YouDub source pin for {task_id}: {exc}") from exc
    provider = value.get("tts_provider", "voxcpm2")
    if provider not in ("voxcpm2", "moss-tts"):
        raise RuntimeError(f"Unsupported pinned TTS provider: {provider}")
    return provider


@contextmanager
def active_tts_provider(task_id: str):
    provider = task_tts_provider(task_id)
    previous = os.environ.get("VIDEOROLL_ACTIVE_TTS_PROVIDER")
    os.environ["VIDEOROLL_ACTIVE_TTS_PROVIDER"] = provider
    try:
        yield provider
    finally:
        if previous is None:
            os.environ.pop("VIDEOROLL_ACTIVE_TTS_PROVIDER", None)
        else:
            os.environ["VIDEOROLL_ACTIVE_TTS_PROVIDER"] = previous


def create(video: Path, srt: Path, *, direction: str = "en-zh",
           task_id: str | None = None, audio_only: bool = False) -> dict:
    if direction not in ("en-zh", "ja-zh", "zh-en"):
        raise ValueError("Unsupported YouDub language direction")
    if not video.is_file() or video.stat().st_size < 1024 or not srt.is_file():
        raise ValueError("Missing or empty video/SRT")
    config, database = load_database(initialize_db=not (RUNTIME / "data/youdub.sqlite").is_file())
    from backend.app.adapters.local_video import uploaded_video_dir
    from backend.app.adapters.local_subtitles import uploaded_subtitle_dir, parse_srt
    from backend.app.youtube import LOCAL_UPLOAD_DIRECTIONS
    if direction not in LOCAL_UPLOAD_DIRECTIONS:
        raise ValueError("Unsupported upstream local direction")
    cues = parse_srt(srt.read_text(encoding="utf-8-sig"))
    task_id = str(uuid.UUID(task_id)) if task_id else str(uuid.uuid4())
    if retry_sqlite_transaction(database.get_task, task_id):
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
    retry_sqlite_transaction(database.create_task, url, task_id=task_id, output_mode="both", execution_mode="auto")
    retry_sqlite_transaction(database.update_task, task_id, title=video.stem)
    return {"id": task_id, "status": "queued", "segments": len(cues)}


def stage_elapsed(entry, now=None):
    """Observed wall time for the current attempt; skipped stages are unknown."""
    try:
        start = datetime.fromisoformat(entry["started_at"])
        if entry.get("completed_at"):
            end = datetime.fromisoformat(entry["completed_at"])
        elif entry.get("status") == "running":
            end = now or datetime.now(timezone.utc)
        else:
            return None
        return round(max(0.0, (end-start).total_seconds()), 3)
    except (KeyError, TypeError, ValueError):
        return None


def status(task_id: str) -> dict:
    task_id = str(uuid.UUID(task_id))
    # Read only the durable DTO. No torch, librosa, adapters, schema DDL,
    # permission repair or model initialization on a progress poll.
    db_path = RUNTIME / "data/youdub.sqlite"
    uri = "file:" + quote(str(db_path), safe="/") + "?mode=ro"
    # Retry the entire read snapshot; never fabricate a successful receipt.
    # Bound retry time and reopen the connection after SQLITE_BUSY/LOCKED.
    for attempt in range(5):
        conn = None
        try:
            conn = sqlite3.connect(uri, uri=True, timeout=0.5)
            conn.row_factory = sqlite3.Row
            conn.execute("BEGIN")
            row = conn.execute("SELECT id,status,current_stage,session_path,final_video_path,error_message FROM tasks WHERE id=?", (task_id,)).fetchone()
            if row is None:
                raise LookupError(f"Unknown YouDub task {task_id}")
            task = dict(row)
            task["stages"] = [dict(r) for r in conn.execute(
                "SELECT name,status,progress,error_message,last_message,started_at,completed_at FROM task_stages WHERE task_id=? ORDER BY CASE name WHEN 'download' THEN 1 WHEN 'separate' THEN 2 WHEN 'asr' THEN 3 WHEN 'asr_fix' THEN 4 WHEN 'translate' THEN 5 WHEN 'split_audio' THEN 6 WHEN 'tts' THEN 7 WHEN 'merge_audio' THEN 8 WHEN 'merge_video' THEN 9 ELSE 99 END", (task_id,))]
            break
        except sqlite3.OperationalError as exc:
            if not sqlite_busy(exc) or attempt == 4:
                raise
            print(f"YouDub status busy retry={attempt+1}", file=sys.stderr, flush=True)
        finally:
            if conn is not None:
                conn.close()
        time.sleep(0.1 * (attempt+1))
    result = {
        "id": task_id, "status": task["status"],
        "current_stage": task.get("current_stage"),
        "stages": [{"name": entry["name"], "status": entry["status"],
                    "progress": entry.get("progress"),
                    "message": entry.get("last_message"),
                    "started_at": entry.get("started_at"),
                    "completed_at": entry.get("completed_at"),
                    "elapsed_seconds": stage_elapsed(entry),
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
            if separation_only:
                from gpu_cooperative import demucs_memory
                # A queued release request can be served only between resident
                # jobs. The lifetime lease is authoritative even if IPC fails.
                try:
                    resident_request("release_idle", timeout=0.5)
                except (OSError, RuntimeError, ValueError):
                    pass
                with demucs_memory(RUNTIME):
                    # Prefetch only CPU file pages. Demucs still owns the
                    # allocation lease, so no MOSS GPU weights are loaded here.
                    if task_tts_provider(task_id) == "moss-tts":
                        from moss_tts_batch import model_dir
                        from moss_fp16_cache import prefetch_checkpoint
                        advised = prefetch_checkpoint(model_dir())
                        print(f"VideoRoll MOSS prefetch bytes={advised}", file=sys.stderr, flush=True)
                    return run_locked(task_id, separation_only=True)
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
    from backend.app.devices import MANAGED_COMPONENTS, resolve_device
    cuda_devices = {resolve_device(component).selected for component in MANAGED_COMPONENTS}
    # CPU-only merge doesn't need to create a second CUDA context while
    # another task is generating speech.
    if not merge_only:
        for device in sorted(cuda_devices):
            if device == "cuda" or device.startswith("cuda:"):
                import torch
                require_cuda_compute(torch, device)
    runner = pipeline.PipelineRunner(str(uuid.UUID(task_id)))
    boundary = "separate" if separation_only else "tts" if parallel_phases() and not merge_only else None
    with active_tts_provider(task_id):
        if boundary is None:
            runner.run()
        else:
            runner.run(stop_after=boundary)
    result = status(task_id)
    if result["status"] == "failed" and cuda_device_error(result.get("error")):
        raise GPUNotReady(str(result["error"]))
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
    _, database = load_database()
    prior = status(task_id)
    if prior['status'] != 'failed':
        raise RuntimeError('Only failed YouDub tasks can resume')
    # This is YouDub's own native stage-resume routine: completed stages and
    # valid generated WAVs remain untouched.
    retry_sqlite_transaction(database.reset_failed_for_resume, str(uuid.UUID(task_id)))
    return status(task_id)


def interrupt(task_id: str) -> dict:
    _, database = load_database()
    prior = status(task_id)
    if prior['status'] not in ('running', 'queued'):
        raise RuntimeError('Only unfinished native jobs can be marked interrupted')
    # Caller must terminate and wait for PipelineRunner process first; this
    # only reconciles its native stage DB for upstream resume support.
    task_id = str(uuid.UUID(task_id))
    current = prior.get('current_stage')
    def mark_interrupted():
        # Keep both changes in one transaction and retain completed stages.
        from contextlib import closing
        with closing(database.connect()) as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            if current:
                conn.execute("UPDATE task_stages SET status='failed', error_message=? WHERE task_id=? AND name=? AND status IN ('pending','running')",
                             ('Interrupted by VideoRoll controller', task_id, current))
            conn.execute("UPDATE tasks SET status='failed', error_message=? WHERE id=? AND status IN ('running','queued')",
                         ('Interrupted by VideoRoll controller', task_id))
    retry_sqlite_transaction(mark_interrupted)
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
        if prior["status"] in ("running", "failed"):
            # The upstream reset handles both failed and running stages in
            # one transaction. Avoid importing the pipeline twice or writing
            # a transient failed state before reopening a resumable task.
            _, database = load_database()
            retry_sqlite_transaction(database.reset_failed_for_resume, str(uuid.UUID(task_id)))
            return status(task_id)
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
            message = str(result.get("error") or "Resident inference failed")
            if result.get("error_code") == "cuda_gpu_not_ready":
                raise GPUNotReady(message)
            raise RuntimeError(message)
        return result.get("result") or {}


def serve_resident() -> None:
    """Keep the task-pinned YouDub TTS provider resident across serialized jobs."""
    import gc
    from backend.app.adapters import voxcpm
    from backend.app import gpu_memory
    import torch

    os.environ["VIDEOROLL_YOUDUB_RESIDENT"] = "1"
    config, database, pipeline = load_upstream()
    original_stage_release = gpu_memory.release_stage_memory

    def _release_nonresident_stage(stage: str):
        if stage == "tts":
            return None
        return original_stage_release(stage)

    gpu_memory.release_stage_memory = _release_nonresident_stage

    def _release_nonresident_task():
        return gpu_memory._release_memory(
            "resident task finally",
            (("backend.app.adapters.whisper_asr", "Whisper"),),
        )

    gpu_memory.release_task_memory = _release_nonresident_task
    from gpu_cooperative import torch_dubbing_unit, torch_exclusive_dubbing_unit
    from moss_tts_batch import is_loaded as moss_is_loaded
    from moss_tts_batch import acquire_memory_lease, idle_release_due, load_moss, release_moss, trim_idle_cpu_cache

    resident_provider = {"value": None}
    last_used = time.monotonic()
    idle_released = False

    def require_gpu_headroom(provider: str) -> None:
        require_cuda_compute(torch)
        free_bytes, _ = torch.cuda.mem_get_info()
        minimum_mib = 24_000 if provider == "moss-tts" else 12_000
        if free_bytes < minimum_mib * 1024**2:
            free_mib = free_bytes / 1024**2
            raise RuntimeError(
                f"{provider} resident needs {minimum_mib} MiB free after releasing the previous model; "
                f"only {free_mib:.0f} MiB is available"
            )

    def ensure_provider(provider: str) -> None:
        if provider not in ("voxcpm2", "moss-tts"):
            raise RuntimeError(f"Unsupported pinned TTS provider: {provider}")
        if provider == "moss-tts":
            if resident_provider["value"] == provider and moss_is_loaded():
                return
            # Releasing the old model and loading MOSS must be one exclusive
            # GPU transition, otherwise ASR/Demucs could allocate in between.
            acquire_memory_lease(RUNTIME)
            with torch_exclusive_dubbing_unit(RUNTIME):
                try:
                    if getattr(voxcpm, "_MODEL", None) is not None:
                        voxcpm.release_model()
                    require_gpu_headroom(provider)
                    load_moss(RUNTIME)
                except BaseException:
                    release_moss(keep_cpu_cache=True)
                    raise
        else:
            if resident_provider["value"] == provider and getattr(voxcpm, "_MODEL", None) is not None:
                return
            if moss_is_loaded():
                # Switching away from the 8B model also drains all cooperative
                # CUDA work before releasing its allocations and loading VoxCPM2.
                with torch_exclusive_dubbing_unit(RUNTIME):
                    release_moss()
                    if getattr(voxcpm, "_MODEL", None) is None:
                        require_gpu_headroom(provider)
                        voxcpm._load_model()
            elif getattr(voxcpm, "_MODEL", None) is None:
                with torch_dubbing_unit(RUNTIME):
                    require_gpu_headroom(provider)
                    voxcpm._load_model()
        resident_provider["value"] = provider

    def configured_provider() -> str:
        try:
            value = json.loads((RUNTIME / "videoroll-control.json").read_text())
        except (OSError, ValueError):
            value = {}
        provider = value.get("tts_provider", "voxcpm2")
        return provider if provider in ("voxcpm2", "moss-tts") else "voxcpm2"

    initial_provider = os.getenv(
        "VIDEOROLL_RESIDENT_TTS_PROVIDER", configured_provider()
    )
    ensure_provider(initial_provider)
    last_used = time.monotonic()

    def release_idle_moss() -> bool:
        nonlocal idle_released
        if resident_provider["value"] != "moss-tts" or not moss_is_loaded():
            return False
        with torch_exclusive_dubbing_unit(RUNTIME):
            release_moss(keep_cpu_cache=True)
        idle_released = True
        print(json.dumps({"status": "resident_idle_released", "provider": "moss-tts",
                          "free_mib": torch.cuda.mem_get_info()[0] // 1024**2}), flush=True)
        return True

    if RESIDENT_SOCKET.exists():
        try:
            resident_request("ping", timeout=0.5)
        except (OSError, RuntimeError, ValueError):
            RESIDENT_SOCKET.unlink(missing_ok=True)
        else:
            raise RuntimeError("Resident YouDub already serving")

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            nonlocal last_used, idle_released
            try:
                message = json.loads(self.rfile.readline(8192))
                action = message.get("command")
                if action == "ping":
                    provider = resident_provider["value"]
                    loaded = (
                        moss_is_loaded()
                        if provider == "moss-tts"
                        else getattr(voxcpm, "_MODEL", None) is not None
                    )
                    result = {
                        "gpu_loaded": loaded,
                        "provider": provider,
                        "idle_released": idle_released and not loaded,
                        "pid": os.getpid(),
                    }
                elif action == "release_idle":
                    result = {"released": release_idle_moss()}
                elif action == "run":
                    task_id = str(uuid.UUID(message["task_id"]))
                    try:
                        provider = task_tts_provider(task_id)
                        ensure_provider(provider)
                        idle_released = False
                        # Whole-pipeline mode performs separation before TTS.
                        # Do not carry the 8B allocation into that phase.
                        if provider == "moss-tts" and not parallel_phases():
                            release_idle_moss()
                        result = run(task_id)
                        if provider == "moss-tts" and moss_is_loaded():
                            idle_released = False
                            from gpu_cooperative import demucs_waiting
                            # A live Demucs waiter wins at this completed TTS
                            # boundary instead of waiting for the idle timeout.
                            if demucs_waiting(RUNTIME):
                                release_idle_moss()
                        gc.collect()
                        torch.cuda.empty_cache()
                    finally:
                        # Polling status is not usage; successful or failed work is.
                        last_used = time.monotonic()
                else:
                    raise ValueError("unsupported resident action")
                self.wfile.write(
                    (json.dumps({"ok": True, "result": result}) + "\n").encode()
                )
            except (BrokenPipeError, ConnectionResetError):
                # A bounded status/release client can leave while the serial
                # server finishes work. Never turn that into a task failure.
                return
            except BaseException as exc:
                try:
                    self.wfile.write(
                        (json.dumps({
                            "ok": False,
                            "error": f"{type(exc).__name__}: {exc}",
                            "error_code": "cuda_gpu_not_ready" if isinstance(exc, GPUNotReady) else None,
                        }) + "\n").encode()
                    )
                except (BrokenPipeError, ConnectionResetError):
                    return

    class Server(socketserver.UnixStreamServer):
        allow_reuse_address = False

        def service_actions(self):
            nonlocal idle_released
            if resident_provider["value"] == "moss-tts" and not moss_is_loaded():
                try:
                    trim_idle_cpu_cache()
                except Exception as exc:
                    print(f"MOSS CPU cache trim failed: {type(exc).__name__}: {exc}", flush=True)
            # UnixStreamServer is single-threaded: this callback cannot run
            # concurrently with a task or model load. Leave VoxCPM2 unchanged.
            from gpu_cooperative import demucs_waiting
            if (resident_provider["value"] == "moss-tts" and moss_is_loaded()
                    and (demucs_waiting(RUNTIME) or idle_release_due(RUNTIME, last_used, time.monotonic()))):
                try:
                    release_idle_moss()
                except Exception as exc:
                    print(f"MOSS idle release failed: {type(exc).__name__}: {exc}", flush=True)

    try:
        with Server(str(RESIDENT_SOCKET), Handler) as server:
            os.chmod(RESIDENT_SOCKET, 0o600)
            print(json.dumps({
                "status": "resident_ready",
                "provider": initial_provider,
                "pid": os.getpid(),
            }), flush=True)
            server.serve_forever(poll_interval=1)
    finally:
        RESIDENT_SOCKET.unlink(missing_ok=True)


def cleanup_completed(task_id: str, job_id: str) -> dict:
    """Remove only the exact completed task's native cache, not its ledger."""
    task_id, job_id = str(uuid.UUID(task_id)), str(uuid.UUID(job_id))
    with task_guard(task_id):
        with sqlite3.connect("file:" + quote(str(RUNTIME / "data/youdub.sqlite"), safe="/") + "?mode=ro",
                             uri=True, timeout=2) as conn:
            row = conn.execute("SELECT status,session_path FROM tasks WHERE id=?", (task_id,)).fetchone()
        session = RUNTIME / "workfolder" / "local" / ("source__" + task_id)
        if row is None or row[0] != "succeeded" or row[1] != str(session):
            return {"eligible": False, "deleted_bytes": 0, "deleted_dirs": 0}
        paths = [session, RUNTIME / "workfolder" / "_uploads" / task_id]
        paths += [RUNTIME / name / job_id for name in (
            ".videoroll-local-render", ".videoroll-local-render-layout-v2",
            ".videoroll-local-p1-mux-v1")]
        # Validate all ancestors before touching any directory; never traverse
        # symlinks or remove a directory belonging to another native task.
        for path in paths:
            for component in [path, *path.parents]:
                if component == RUNTIME:
                    break
                if component.is_symlink() or (component.exists() and not component.is_dir()):
                    raise RuntimeError("Unsafe YouDub cache path")
        deleted_bytes = deleted_dirs = 0
        deleting = False
        try:
            for path in paths:
                if not path.exists():
                    continue
                size = 0
                for root, dirs, files in os.walk(path, followlinks=False):
                    for name in files:
                        entry = Path(root) / name
                        st = entry.lstat()
                        if not entry.is_symlink() and st.st_nlink == 1:
                            size += st.st_blocks * 512
                deleting = True
                shutil.rmtree(path)
                deleted_bytes += size
                deleted_dirs += 1
        except Exception:
            # rmtree can fail after removing individual entries. Only count
            # confirmed whole directories, never the interrupted directory.
            return {"eligible": True, "cleanup_status": "partial" if deleting else "failed",
                    "deleted_bytes": deleted_bytes, "deleted_dirs": deleted_dirs}
        return {"eligible": True, "deleted_bytes": deleted_bytes, "deleted_dirs": deleted_dirs}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    for value in ("prepare", "create", "run", "run-separate", "run-merge", "status", "resume", "interrupt", "recover", "serve", "cleanup-completed"):
        mode.add_argument("--" + value, action="store_true")
    parser.add_argument("--audio-only", action="store_true")
    parser.add_argument("--video", type=Path)
    parser.add_argument("--srt", type=Path)
    parser.add_argument("--direction", default="en-zh")
    parser.add_argument("--task-id")
    parser.add_argument("--job-id")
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
    elif a.cleanup_completed:
        result = cleanup_completed(a.task_id, a.job_id)
        if "cleanup_status" in result:
            print(json.dumps(result), flush=True)
            raise SystemExit(45)  # older consumers must not accept this as success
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
    try:
        main()
    except GPUNotReady as exc:
        if os.getenv("VIDEOROLL_YOUDUB_STATUS_PROTOCOL") == "2":
            print(json.dumps({"error_code": "cuda_gpu_not_ready", "detail": str(exc)[:1000],
                              "pid": os.getpid()}),
                  file=sys.stderr, flush=True)
            raise SystemExit(46) from None
        raise
    except sqlite3.OperationalError as exc:
        if os.getenv("VIDEOROLL_YOUDUB_STATUS_PROTOCOL") == "2" and sqlite_busy(exc):
            print("VIDEOROLL_YOUDUB_SQLITE_BUSY", file=sys.stderr, flush=True)
            raise SystemExit(45) from None
        raise
