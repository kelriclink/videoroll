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
    """One pending ASR requester gets first refusal at a compute boundary.

    The ASR lane serializes requesters. A kernel-owned marker exists only
    during acquisition, never while waiting for free VRAM or running ASR.
    Keep exclusive intent while transitioning from burst to shared compute.
    """
    root = Path(runtime)
    with (root / ".videoroll-asr-admission-wait-v1.lock").open("a") as waiting, (
            root / ".videoroll-gpu-intent-v1.lock").open("a") as intent, (
            root / ".videoroll-gpu-compute-v1.lock").open("a") as compute:
        if not try_lock(waiting, fcntl.LOCK_EX, deadline):
            yield None
            return
        acquired = False
        intent_owned = False
        try:
            intent_owned = try_lock(intent, fcntl.LOCK_EX, deadline)
            mode = None
            if intent_owned:
                if not warm:
                    acquired = try_lock(compute, fcntl.LOCK_EX, deadline)
                    mode = "exclusive" if acquired else None
                elif priority:
                    until = min(deadline, time.monotonic()+DRAIN_SECONDS)
                    acquired = try_lock(compute, fcntl.LOCK_EX, until)
                    mode = "burst" if acquired else None
                    if not acquired:
                        acquired = try_lock(compute, fcntl.LOCK_SH, deadline)
                        mode = "parallel_fallback" if acquired else None
                else:
                    acquired = try_lock(compute, fcntl.LOCK_SH, deadline)
                    mode = "parallel" if acquired else None
                if mode in ("parallel", "parallel_fallback"):
                    fcntl.flock(intent, fcntl.LOCK_UN)
                    intent_owned = False
            fcntl.flock(waiting, fcntl.LOCK_UN)
            yield mode
        finally:
            if acquired:
                fcntl.flock(compute, fcntl.LOCK_UN)
            if intent_owned:
                fcntl.flock(intent, fcntl.LOCK_UN)
            fcntl.flock(waiting, fcntl.LOCK_UN)


def yield_to_waiting_asr(runtime, seconds=5.0):
    # Only outside compute/intent. Bounded preference prevents an endless
    # sequence of newly arriving ASR requests starving MOSS.
    with (Path(runtime) / ".videoroll-asr-admission-wait-v1.lock").open("a") as marker:
        if try_lock(marker, fcntl.LOCK_SH, time.monotonic()+seconds):
            fcntl.flock(marker, fcntl.LOCK_UN)


@contextmanager
def moss_demucs_memory(runtime, *, priority=False):
    """Fence whole Demucs allocations against MOSS model residency.

    MOSS takes an exclusive admission marker while waiting for the current
    Demucs lease to drain. New Demucs jobs take a shared marker before waiting
    for the memory lease, so they cannot repeatedly jump ahead of MOSS.
    The marker is released as soon as the memory lease is acquired.
    """
    root = Path(runtime)
    with (root / ".videoroll-moss-demucs-memory-wait-v1.lock").open("a") as waiting, (
        root / ".videoroll-moss-demucs-memory-v1.lock").open("a") as lease:
        fcntl.flock(waiting, fcntl.LOCK_EX if priority else fcntl.LOCK_SH)
        try:
            fcntl.flock(lease, fcntl.LOCK_EX)
        finally:
            fcntl.flock(waiting, fcntl.LOCK_UN)
        try:
            yield
        finally:
            fcntl.flock(lease, fcntl.LOCK_UN)


def demucs_waiting(runtime):
    """A kernel-owned marker remains visible even when resident IPC times out."""
    for name in (".videoroll-demucs-admission-wait-v1.lock",
                 ".videoroll-demucs-memory-wait-v1.lock"):
        with (Path(runtime) / name).open("a") as marker:
            try:
                fcntl.flock(marker, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
            fcntl.flock(marker, fcntl.LOCK_UN)
    return False


@contextmanager
def demucs_memory(runtime):
    """Advertise waiting only until Demucs owns the lifetime memory lease."""
    with (Path(runtime) / ".videoroll-demucs-memory-wait-v1.lock").open("a") as marker:
        fcntl.flock(marker, fcntl.LOCK_EX)
        with moss_demucs_memory(runtime):
            fcntl.flock(marker, fcntl.LOCK_UN)
            yield


@contextmanager
def exclusive_compute_unit(runtime):
    """Drain all cooperative CUDA work before memory-heavy MOSS inference."""
    root = Path(runtime)
    yield_to_waiting_asr(root)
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
