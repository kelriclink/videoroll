"""Cooperative V100 compute boundaries; never stop a live GPU kernel.

Lock order: legacy GPU fence -> backend lane -> MOSS/Demucs memory lease -> intent -> compute.
A priority requester may drain the current shared units for at most two
seconds. If a long unit cannot finish, it falls back to normal overlap.
All leases are kernel-owned flock descriptors, not persistent flags.
"""
from contextlib import contextmanager
import fcntl
import os
from pathlib import Path
import time

DRAIN_SECONDS = 2.0


def dubbing_enabled():
    return (os.getenv("VIDEOROLL_V2_CUDA_ASR_OVERLAP") == "1"
            and os.getenv("VIDEOROLL_V2_CUDA_ASR_ADAPTIVE") == "1"
            and os.getenv("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL") == "1"
            and os.getenv("VIDEOROLL_V2_DUBBING_BACKEND") != "index-echo")


def try_lock(file, mode, deadline):
    while True:
        try:
            fcntl.flock(file, mode | fcntl.LOCK_NB)
            return True
        except BlockingIOError:
            if time.monotonic() >= deadline:
                return False
            time.sleep(min(.025, max(0, deadline-time.monotonic())))


@contextmanager
def compute_unit(runtime, priority=False, drain_seconds=DRAIN_SECONDS):
    root=Path(runtime)
    with (root/".videoroll-gpu-intent-v1.lock").open("a") as intent, (
            root/".videoroll-gpu-compute-v1.lock").open("a") as compute:
        if priority:
            deadline=time.monotonic()+drain_seconds
            if try_lock(intent,fcntl.LOCK_EX,deadline):
                if try_lock(compute,fcntl.LOCK_EX,deadline):
                    try:
                        yield "burst"
                    finally:
                        fcntl.flock(compute,fcntl.LOCK_UN)
                        fcntl.flock(intent,fcntl.LOCK_UN)
                    return
                fcntl.flock(intent,fcntl.LOCK_UN)
        # Holding intent only while entering prevents new shared work from
        # bypassing a pending burst. Kernel release also handles process death.
        fcntl.flock(intent,fcntl.LOCK_SH)
        fcntl.flock(compute,fcntl.LOCK_SH)
        fcntl.flock(intent,fcntl.LOCK_UN)
        try:
            yield "parallel_fallback" if priority else "parallel"
        finally:
            fcntl.flock(compute,fcntl.LOCK_UN)


@contextmanager
def bounded_admission_unit(runtime, *, warm, priority, deadline):
    """ASR's deadline includes lock contention, not just free-memory polling.

    Return None when no safe gate is available; never hold intent on timeout.
    Cold model loading drains all cooperative GPU kernels.
    """
    root = Path(runtime)
    with (root / ".videoroll-gpu-intent-v1.lock").open("a") as intent, (
            root / ".videoroll-gpu-compute-v1.lock").open("a") as compute:
        modes = [(fcntl.LOCK_EX, "exclusive")] if not warm else (
            [(fcntl.LOCK_EX, "burst"), (fcntl.LOCK_SH, "parallel_fallback")]
            if priority else [(fcntl.LOCK_SH, "parallel")])
        for lock_mode, name in modes:
            until = min(deadline, time.monotonic() + DRAIN_SECONDS) if name == "burst" else deadline
            if not try_lock(intent, lock_mode, until):
                continue
            acquired = False
            try:
                acquired = try_lock(compute, lock_mode, until)
                if not acquired:
                    continue
                if lock_mode == fcntl.LOCK_SH:
                    fcntl.flock(intent, fcntl.LOCK_UN)
                yield name
                return
            finally:
                if acquired:
                    fcntl.flock(compute, fcntl.LOCK_UN)
                fcntl.flock(intent, fcntl.LOCK_UN)
        yield None


@contextmanager
def moss_demucs_memory(runtime):
    """Fence whole Demucs allocations against MOSS model residency.

    Compute locks alone cannot protect allocations between kernel launches.
    Take this lease before any compute gate and release only after GPU cleanup.
    """
    with (Path(runtime) / ".videoroll-moss-demucs-memory-v1.lock").open("a") as lease:
        fcntl.flock(lease, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lease, fcntl.LOCK_UN)


@contextmanager
def exclusive_compute_unit(runtime):
    """Drain all cooperative CUDA work before memory-heavy MOSS inference."""
    root = Path(runtime)
    with (root / ".videoroll-gpu-intent-v1.lock").open("a") as intent, (
        root / ".videoroll-gpu-compute-v1.lock"
    ).open("a") as compute:
        # Exclusive intent prevents new shared jobs entering while the
        # exclusive compute lease waits for existing kernels to finish.
        fcntl.flock(intent, fcntl.LOCK_EX)
        try:
            fcntl.flock(compute, fcntl.LOCK_EX)
            try:
                yield "exclusive"
            finally:
                fcntl.flock(compute, fcntl.LOCK_UN)
        finally:
            fcntl.flock(intent, fcntl.LOCK_UN)


@contextmanager
def dubbing_unit(runtime=None):
    if not dubbing_enabled():
        yield "disabled"
        return
    if runtime is None:
        runtime=os.environ["VIDEOROLL_YOUDUB_RUNTIME"]
    with compute_unit(runtime) as mode:
        yield mode

@contextmanager
def torch_dubbing_unit(runtime=None):
    """Hold the shared gate until any launched PyTorch work has completed."""
    with dubbing_unit(runtime) as mode:
        try:
            yield mode
        finally:
            if mode != "disabled":
                import torch
                if torch.cuda.is_initialized():
                    torch.cuda.synchronize()


@contextmanager
def torch_exclusive_dubbing_unit(runtime=None):
    """Serialize memory-heavy model loading/inference against cooperative GPU work."""
    if runtime is None:
        runtime = os.environ["VIDEOROLL_YOUDUB_RUNTIME"]
    with exclusive_compute_unit(runtime) as mode:
        try:
            yield mode
        finally:
            import torch
            if torch.cuda.is_initialized():
                torch.cuda.synchronize()

@contextmanager
def torch_stream_dubbing_unit(runtime=None):
    """Demucs explicitly submits each model's work to its own current stream."""
    with dubbing_unit(runtime) as mode:
        try:
            yield mode
        finally:
            if mode != "disabled":
                import torch
                if torch.cuda.is_initialized():
                    torch.cuda.current_stream().synchronize()
