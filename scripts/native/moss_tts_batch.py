"""VideoRoll MOSS-TTS-v1.5 provider for the existing YouDub TTS stage.

The upstream YouDub pipeline, subtitle timeline, Demucs, audio alignment and
video handoff remain unchanged. This module only replaces generate_tts when a
Rust-pinned task selects the MOSS provider.
"""
from __future__ import annotations

from collections import OrderedDict
from contextlib import contextmanager, nullcontext
import gc
import hashlib
import json
import os
from pathlib import Path
import tempfile
import threading
import time
import types

_MODEL = None
_PROCESSOR = None
_CODEC = None
_CODEC_DEVICE = "cpu"
_RUNTIME: Path | None = None
_LOCK = threading.RLock()
_REFERENCE_CACHE: OrderedDict[str, object] = OrderedDict()
_REFERENCE_CACHE_BYTES = 0
_REFERENCE_CACHE_LIMIT = 64 * 1024 * 1024
_MEMORY_LEASE = None
_MEMORY_LEASE_ROOT = None


def model_dir() -> Path:
    return Path(os.getenv(
        "MOSS_TTS_MODEL_DIR",
        "/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5",
    )).expanduser()


def codec_dir() -> Path:
    return Path(os.getenv(
        "MOSS_TTS_CODEC_DIR",
        "/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer",
    )).expanduser()


def installed() -> bool:
    model = model_dir()
    codec = codec_dir()
    model_files = (
        "config.json",
        "chat_template.jinja",
        "model.safetensors.index.json",
        "model-00001-of-00004.safetensors",
        "model-00002-of-00004.safetensors",
        "model-00003-of-00004.safetensors",
        "model-00004-of-00004.safetensors",
    )
    codec_files = (
        "config.json",
        "model.safetensors.index.json",
        "model-00001-of-00002.safetensors",
        "model-00002-of-00002.safetensors",
    )
    return (
        model.is_absolute()
        and codec.is_absolute()
        and all((model / name).is_file() for name in model_files)
        and all((codec / name).is_file() for name in codec_files)
        and all((model / name).stat().st_size > 1_000_000_000
                for name in model_files[3:])
        and all((codec / name).stat().st_size > 1_000_000_000
                for name in codec_files[2:])
    )


def options(runtime: Path) -> tuple[bool, int]:
    try:
        value = json.loads((Path(runtime) / "videoroll-control.json").read_text())
    except (OSError, ValueError):
        value = {}
    auto = value.get("moss_auto_batch", True) is True
    size = value.get("moss_batch_size", 16)
    size = min(32, max(1, size)) if type(size) is int else 16
    return auto, size if auto else 1


def idle_seconds(runtime: Path) -> int:
    """A heavy resident model yields VRAM after a bounded idle interval."""
    try:
        value = json.loads((Path(runtime) / "videoroll-control.json").read_text())
        timeout = value.get("moss_idle_seconds", 60)
    except (OSError, ValueError, AttributeError):
        timeout = 60
    return timeout if type(timeout) is int and 15 <= timeout <= 600 else 60


def idle_release_due(runtime: Path, last_used: float, now: float) -> bool:
    return now - last_used >= idle_seconds(runtime)


def expected_frames(item: dict) -> int:
    start = item.get("start_time", 0)
    end = item.get("end_time", 0)
    try:
        duration_ms = max(0, int(end) - int(start))
    except (TypeError, ValueError):
        duration_ms = 0
    # MOSS's audio-token rate is approximately 12.5 Hz. Keep a bounded
    # fallback for legacy rows without a usable timeline.
    if duration_ms <= 0:
        text = str(item.get("dst") or item.get("target_text") or "")
        return min(2048, max(32, len(text) * 2))
    return min(2048, max(8, round(duration_ms * 0.0125)))


def groups(rows: list[dict], size: int) -> list[list[dict]]:
    ordered = sorted(
        rows,
        key=lambda row: (
            row["expected_frames"],
            row["text_tokens"],
            row["index"],
        ),
    )
    return [ordered[i:i + size] for i in range(0, len(ordered), size)]


def _language(item: dict) -> str:
    code = str(item.get("dst_lang") or "zh").lower().split("-")[0]
    return {
        "zh": "Chinese",
        "en": "English",
        "ja": "Japanese",
        "ko": "Korean",
    }.get(code, "Chinese")


def _read_runtime_provider(runtime: Path) -> str:
    try:
        value = json.loads((Path(runtime) / "videoroll-control.json").read_text())
    except (OSError, ValueError):
        value = {}
    provider = value.get("tts_provider", "voxcpm2")
    return provider if provider in ("voxcpm2", "moss-tts") else "voxcpm2"


def _move_codec(device: str) -> None:
    global _CODEC_DEVICE
    if _CODEC is None or _CODEC_DEVICE == device:
        return
    started = time.monotonic()
    previous = _CODEC_DEVICE
    try:
        _CODEC.to(device)
    except BaseException:
        # Module.to may leave a partially moved module on failure.
        _CODEC.to("cpu")
        _CODEC_DEVICE = "cpu"
        raise
    _CODEC_DEVICE = device
    print(f"VideoRoll MOSS timing phase=codec_transfer from={previous} to={device} seconds={time.monotonic()-started:.3f}", flush=True)


def _adaptive_codec_enabled() -> bool:
    # Validated on V100; preserve window mode as an emergency opt-out.
    return os.getenv("MOSS_CODEC_RESIDENCY", "adaptive") == "adaptive"


def _asr_waiting(runtime) -> bool:
    import fcntl
    if runtime is None:
        return False
    # ASR owns its lane even when free VRAM is below admission minimum.
    # Checking only the compute-admission marker misses that waiting state.
    for name in (".videoroll-cuda-asr-slot.lock",
                 ".videoroll-asr-admission-wait-v1.lock"):
        with (Path(runtime) / name).open("a") as marker:
            try:
                fcntl.flock(marker, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
            fcntl.flock(marker, fcntl.LOCK_UN)
    return False


def _codec_boundary(runtime, *, force=False):
    """Called while holding the GPU compute gate, before yielding to ASR."""
    if force or not _adaptive_codec_enabled():
        _move_codec("cpu")
        return
    if _CODEC_DEVICE != "cuda":
        return
    import torch
    torch.cuda.synchronize()
    torch.cuda.empty_cache()
    free = torch.cuda.mem_get_info()[0]
    # Cold ASR admission requires 10,000 MiB; keep a small margin.
    reserve = (10500 if _asr_waiting(runtime) else 4096) * 2**20
    if free < reserve:
        print(f"VideoRoll MOSS codec_evicted free_mib={free//2**20} reserve_mib={reserve//2**20}", flush=True)
        _move_codec("cpu")
        torch.cuda.empty_cache()


def _ensure_processor():
    global _PROCESSOR, _CODEC, _CODEC_DEVICE
    if _PROCESSOR is not None:
        return _PROCESSOR
    if not installed():
        raise RuntimeError(
            f"MOSS model files are incomplete: model={model_dir()} codec={codec_dir()}"
        )
    from transformers import AutoProcessor, processing_utils
    from transformers.dynamic_module_utils import get_cached_module_file

    # Transformers 4.57 local dynamic imports copy only direct dependencies.
    # Prime all trusted local source modules before resolving the processor or
    # model class; a clean service-owned cache must work without prior runs.
    for source in sorted(model_dir().glob('*.py')):
        if source.name != '__init__.py':
            get_cached_module_file(str(model_dir()), source.name, local_files_only=True)

    if not hasattr(processing_utils, "MODALITY_TO_BASE_CLASS_MAPPING"):
        processing_utils.MODALITY_TO_BASE_CLASS_MAPPING = {}
        processing_utils.AUTO_TO_BASE_CLASS_MAPPING["AutoModel"] = "PreTrainedModel"

    processor = AutoProcessor.from_pretrained(
        str(model_dir()),
        codec_path=str(codec_dir()),
        trust_remote_code=True,
    )
    processor.tokenizer.chat_template = (
        model_dir() / "chat_template.jinja"
    ).read_text(encoding="utf-8")
    codec = processor.audio_tokenizer
    codec.eval().to("cpu")
    _PROCESSOR = processor
    _CODEC = codec
    _CODEC_DEVICE = "cpu"
    return _PROCESSOR


def _rmsnorm_fp32(self, hidden_states):
    import torch
    values = hidden_states.float()
    variance = values.square().mean(dim=-1, keepdim=True)
    values = values * torch.rsqrt(variance + self.variance_epsilon)
    return (values * self.weight.float()).to(self.weight.dtype)


def _attention_fp32(module, query, key, value, attention_mask, scaling,
                    dropout=0.0, **kwargs):
    import torch
    import torch.nn.functional as F
    from transformers.models.qwen3 import modeling_qwen3 as qwen3

    key_states = qwen3.repeat_kv(key, module.num_key_value_groups)
    value_states = qwen3.repeat_kv(value, module.num_key_value_groups)
    scores = torch.matmul(
        query.float(), key_states.float().transpose(2, 3)
    ) * scaling
    if attention_mask is not None:
        scores = scores + attention_mask[
            :, :, :, :key_states.shape[-2]
        ].float()
    probabilities = F.softmax(scores, dim=-1, dtype=torch.float32)
    probabilities = F.dropout(
        probabilities, p=dropout, training=module.training
    )
    output = torch.matmul(probabilities.to(value_states.dtype), value_states)
    return output.transpose(1, 2).contiguous(), None


@contextmanager
def _stable_attention():
    from transformers.models.qwen3 import modeling_qwen3 as qwen3
    previous = qwen3.eager_attention_forward
    qwen3.eager_attention_forward = _attention_fp32
    try:
        yield
    finally:
        qwen3.eager_attention_forward = previous


def _io_snapshot():
    """Measure actual storage reads separately from page-cache access."""
    import resource
    usage = resource.getrusage(resource.RUSAGE_SELF)
    counters = {}
    try:
        for line in Path("/proc/self/io").read_text().splitlines():
            key, value = line.split(":", 1)
            counters[key] = int(value)
    except (OSError, ValueError):
        pass
    return counters.get("read_bytes", 0), usage.ru_majflt, usage.ru_inblock


def _ensure_model():
    global _MODEL
    if _MODEL is not None:
        return _MODEL
    import torch
    import torch.nn.functional as F
    from transformers import AutoConfig, AutoModel
    from transformers.dynamic_module_utils import get_class_from_dynamic_module
    from transformers.models.qwen3 import modeling_qwen3 as qwen3

    if not torch.cuda.is_available():
        raise RuntimeError("MOSS TTS requires a ready CUDA device")
    _ensure_processor()
    torch.set_num_threads(8)
    torch.set_grad_enabled(False)

    from moss_fp16_cache import validated_cache
    checkpoint = validated_cache(model_dir())
    print(f"VideoRoll MOSS checkpoint={'fp16-cache' if checkpoint else 'original'}", flush=True)
    started = time.monotonic()
    io_before = _io_snapshot()
    load_options = dict(local_files_only=True, dtype=torch.float16,
                        attn_implementation="eager", device_map={"": "cuda"})
    if checkpoint:
        # Use the canonical source's model/config class. The derived directory
        # contains weight data only for purposes of model construction.
        config = AutoConfig.from_pretrained(str(model_dir()), trust_remote_code=True,
                                            local_files_only=True)
        model_class = get_class_from_dynamic_module(config.auto_map['AutoModel'],
                    str(model_dir()), local_files_only=True)
        model = model_class.from_pretrained(str(checkpoint), config=config, **load_options).eval()
    else:
        model = AutoModel.from_pretrained(str(model_dir()), trust_remote_code=True,
                                          **load_options).eval()

    # V100-safe FP32 normalization and sampling path. Patch only this model's
    # RMSNorm instances; the attention function is scoped to generate calls.
    for module in model.modules():
        if isinstance(module, qwen3.Qwen3RMSNorm):
            module.forward = types.MethodType(_rmsnorm_fp32, module)

    mlp = model.language_model.layers[6].mlp
    mlp.down_proj.to(dtype=torch.float32)

    def mlp6_forward(self, hidden_states):
        gate = self.act_fn(self.gate_proj(hidden_states)).float()
        up = self.up_proj(hidden_states).float()
        return self.down_proj(gate * up)

    mlp.forward = types.MethodType(mlp6_forward, mlp)

    for head in model.lm_heads:
        head.to(dtype=torch.float32)

        def head_forward(self, hidden_states):
            return F.linear(hidden_states.float(), self.weight, self.bias)

        head.forward = types.MethodType(head_forward, head)

    for key, value in {
        "pad_token_id": _PROCESSOR.tokenizer.pad_token_id,
        "audio_assistant_gen_slot_token_id": 151656,
        "audio_assistant_delay_slot_token_id": 151662,
        "audio_end_token_id": 151653,
    }.items():
        if getattr(model.config, key, None) is None:
            setattr(model.config, key, value)

    model.generate.__func__.__globals__["tqdm"] = (
        lambda iterable, **kwargs: iterable
    )
    torch.cuda.synchronize()
    _MODEL = model
    io_after = _io_snapshot()
    print(f"VideoRoll MOSS timing phase=weight_io read_bytes={max(0,io_after[0]-io_before[0])} major_faults={max(0,io_after[1]-io_before[1])} input_blocks={max(0,io_after[2]-io_before[2])}", flush=True)
    print(
        "VideoRoll MOSS loaded "
        f"load_seconds={time.monotonic()-started:.3f} "
        f"allocated_gib={torch.cuda.memory_allocated() / 2**30:.2f} "
        f"free_gib={torch.cuda.mem_get_info()[0] / 2**30:.2f}",
        flush=True,
    )
    return _MODEL


def acquire_memory_lease(runtime: Path) -> None:
    global _MEMORY_LEASE, _MEMORY_LEASE_ROOT
    from gpu_cooperative import moss_demucs_memory
    root = Path(runtime).resolve()
    with _LOCK:
        if _MEMORY_LEASE is not None:
            if _MEMORY_LEASE_ROOT != root:
                raise RuntimeError("MOSS residency runtime changed while leased")
            return
        lease = moss_demucs_memory(root, priority=True)
        lease.__enter__()
        _MEMORY_LEASE = lease
        _MEMORY_LEASE_ROOT = root


def load_moss(runtime: Path | None = None) -> None:
    global _RUNTIME
    with _LOCK:
        if runtime is not None:
            _RUNTIME = Path(runtime)
        if _RUNTIME is None:
            raise RuntimeError("MOSS residency requires a runtime path")
        acquire_memory_lease(_RUNTIME)
        try:
            _ensure_model()
        except BaseException:
            release_moss(keep_cpu_cache=True)
            raise


def is_loaded() -> bool:
    return _MODEL is not None


def _host_memory_pressure():
    try:
        values = {k: int(v.split()[0]) for k, v in
                  (line.split(":", 1) for line in Path("/proc/meminfo").read_text().splitlines())
                  if v.strip() and v.split()[0].isdigit()}
        available = values.get("MemAvailable", 0)
        swap_total = values.get("SwapTotal", 0)
        swap_free = values.get("SwapFree", 0)
        return available < 6*1024**2 or (swap_total > 0 and swap_free < swap_total*0.15
                                        and available < 12*1024**2)
    except (OSError, ValueError):
        return False


def trim_idle_cpu_cache():
    with _LOCK:
        if _MODEL is None and _PROCESSOR is not None and _host_memory_pressure():
            release_moss(keep_cpu_cache=False)
            print("VideoRoll MOSS idle CPU codec cache trimmed", flush=True)
            return True
        return False


def release_moss(*, keep_cpu_cache: bool = False) -> bool:
    global _MODEL, _PROCESSOR, _CODEC, _CODEC_DEVICE, _REFERENCE_CACHE_BYTES
    global _MEMORY_LEASE, _MEMORY_LEASE_ROOT
    with _LOCK:
        loaded = _MODEL is not None
        _MODEL = None
        if keep_cpu_cache and not _host_memory_pressure():
            _move_codec("cpu")
        else:
            if keep_cpu_cache:
                print("VideoRoll MOSS CPU codec cache released under host memory pressure", flush=True)
            _PROCESSOR = None
            _CODEC = None
            _CODEC_DEVICE = "cpu"
            _REFERENCE_CACHE.clear()
            _REFERENCE_CACHE_BYTES = 0
        gc.collect()
        if _PROCESSOR is None:
            # glibc can keep freed CPU checkpoint pages in allocator arenas.
            try:
                import ctypes
                ctypes.CDLL("libc.so.6").malloc_trim(0)
            except (OSError, AttributeError):
                pass
        import torch
        if torch.cuda.is_initialized():
            torch.cuda.synchronize()
            torch.cuda.empty_cache()
        if _MEMORY_LEASE is not None:
            _MEMORY_LEASE.__exit__(None, None, None)
            _MEMORY_LEASE = None
            _MEMORY_LEASE_ROOT = None
        return loaded


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _cache_reference(key: str, codes) -> None:
    global _REFERENCE_CACHE_BYTES
    value = codes.detach().to("cpu").contiguous()
    size = value.numel() * value.element_size()
    if size > _REFERENCE_CACHE_LIMIT:
        return
    previous = _REFERENCE_CACHE.pop(key, None)
    if previous is not None:
        _REFERENCE_CACHE_BYTES -= previous.numel() * previous.element_size()
    _REFERENCE_CACHE[key] = value
    _REFERENCE_CACHE_BYTES += size
    while _REFERENCE_CACHE_BYTES > _REFERENCE_CACHE_LIMIT and _REFERENCE_CACHE:
        _, evicted = _REFERENCE_CACHE.popitem(last=False)
        _REFERENCE_CACHE_BYTES -= evicted.numel() * evicted.element_size()


def _reference_groups(missing, max_batch=None):
    """Bound padded samples as well as item count; preserve hash identities."""
    import soundfile as sf
    try:
        limit = max(1, min(32, int(os.getenv("MOSS_REFERENCE_BATCH_SIZE", "8"))))
    except ValueError:
        limit = 8
    if max_batch is not None:
        limit = min(limit, max_batch)
    rows = []
    for digest, path in missing:
        info = sf.info(str(path))
        seconds = info.frames / max(1, info.samplerate)
        rows.append((seconds, digest, path))
    rows.sort(key=lambda row: (row[0], row[1]))
    group = []
    for seconds, digest, path in rows:
        if group and (len(group) >= limit or seconds * (len(group)+1) > 48
                      or seconds > max(1., group[0][0]) * 2):
            yield [(d, p) for _, d, p in group]
            group = []
        group.append((seconds, digest, path))
    if group:
        yield [(d, p) for _, d, p in group]


def _encode_reference_group(processor, group, device, *, defer_cpu=False):
    import torch
    failure = False
    try:
        _move_codec(device)
        with torch.inference_mode():
            encoded = processor.encode_audios_from_path([str(p) for _, p in group])
        if len(encoded) != len(group):
            raise RuntimeError("MOSS reference output count mismatch")
        return [(digest, codes.detach().cpu().contiguous(), device) for (digest, _), codes in zip(group, encoded)]
    except torch.cuda.OutOfMemoryError:
        if device != "cuda":
            raise
        failure = True
    # Leave exception scope before reclaiming tensors.
    if failure:
        gc.collect()
        torch.cuda.empty_cache()
        if len(group) > 1 and _CODEC_DEVICE == "cuda":
            middle = len(group)//2
            print(f"VideoRoll MOSS reference shrink from={len(group)} to={middle}+{len(group)-middle}", flush=True)
            return (_encode_reference_group(processor, group[:middle], "cuda", defer_cpu=defer_cpu)
                    + _encode_reference_group(processor, group[middle:], "cuda", defer_cpu=defer_cpu))
        # The GPU gate must not be held during a potentially slow CPU
        # fallback. The caller moves the codec out and releases the gate.
        if defer_cpu:
            print(f"VideoRoll MOSS reference fallback deferred clips={len(group)} reason=oom", flush=True)
            return [(digest, None, "cpu_pending") for digest, _ in group]
        _move_codec("cpu")
        torch.cuda.empty_cache()
        print(f"VideoRoll MOSS reference fallback clips={len(group)} reason=oom", flush=True)
        return _encode_reference_group(processor, group, "cpu")


def _reference_codes(paths: list[Path], *, runtime=None) -> dict[str, object]:
    import torch
    from contextlib import nullcontext
    from moss_reference_cache import ReferenceStore, model_identity
    processor = _ensure_processor()
    unique = {}
    result = {}
    hashes = {}
    for path in paths:
        path = Path(path)
        if path not in hashes:
            hashes[path] = _sha256(path)
        digest = hashes[path]
        unique.setdefault(digest, path)
    identity = model_identity(model_dir(), codec_dir())
    store = ReferenceStore(Path(runtime) / ".moss-reference-cache", identity) if runtime is not None and os.getenv("MOSS_REFERENCE_DISK_CACHE", "1") != "0" else None
    started = time.monotonic()
    hits = 0
    missing = []
    for digest, path in unique.items():
        key = identity + ":" + digest
        cached = _REFERENCE_CACHE.get(key)
        if cached is not None:
            _REFERENCE_CACHE.move_to_end(key)
        elif store is not None:
            cached = store.get(digest)
        if cached is not None:
            hits += 1
            result[digest] = cached
            _cache_reference(key, cached)
        else:
            missing.append((digest, path))
    groups = list(_reference_groups(missing))
    # Two bounded batches per residency window, then yield GPU to ASR.
    for offset in range(0, len(groups), 2):
        gate = _batch_compute(runtime, "reference_window") if runtime is not None else nullcontext()
        finished = []
        deferred = []
        with gate:
            try:
                for group in groups[offset:offset+2]:
                    free = torch.cuda.mem_get_info()[0] if torch.cuda.is_available() else 0
                    if _CODEC_DEVICE != "cuda" and free < 8 * 1024**3:
                        deferred.extend(group)
                        print(f"VideoRoll MOSS reference fallback deferred clips={len(group)} reason=low_headroom", flush=True)
                        continue
                    tick = time.monotonic()
                    encoded = _encode_reference_group(processor, group, "cuda", defer_cpu=True)
                    waiting = {digest for digest, _, device in encoded if device == "cpu_pending"}
                    deferred.extend((digest, path) for digest, path in group if digest in waiting)
                    finished.extend((digest, codes) for digest, codes, device in encoded if device == "cuda")
                    print(f"VideoRoll MOSS timing phase=reference_batch references={len(group)} gpu={len(group)-len(waiting)} deferred={len(waiting)} seconds={time.monotonic()-tick:.3f}", flush=True)
            finally:
                _codec_boundary(runtime, force=bool(deferred))
        # CPU-only computation and persistence never hold the compute lock.
        for group in _reference_groups(deferred, max_batch=4):
            tick = time.monotonic()
            encoded = _encode_reference_group(processor, group, "cpu")
            finished.extend((digest, codes) for digest, codes, _ in encoded)
            print(f"VideoRoll MOSS timing phase=reference_batch references={len(group)} gpu=0 cpu={len(group)} seconds={time.monotonic()-tick:.3f}", flush=True)
        for digest, codes in finished:
            result[digest] = codes
            _cache_reference(identity + ":" + digest, codes)
        if store is not None:
            store.put_many(finished)
    print(f"VideoRoll MOSS timing phase=reference_encode references={len(missing)} cache_hits={hits} windows={(len(groups)+1)//2} seconds={time.monotonic()-started:.3f}", flush=True)
    return result


def _build_rows(adapter, items, vocals_dir: Path, min_reference_ms: int,
                pending_indices: set[int] | None = None, *, runtime=None):
    import soundfile as sf

    fallbacks, global_fallback = adapter._fallback_references(
        vocals_dir, items, min_reference_ms
    )
    rows = []
    reference_paths = []
    for index, item in enumerate(items, start=1):
        if adapter.is_original_audio(item):
            continue
        if pending_indices is not None and index not in pending_indices:
            continue
        text = adapter._tts_text(item)
        reference = vocals_dir / f"{index:04d}.wav"
        use_fallback = (
            not reference.is_file()
            or sf.info(str(reference)).duration * 1000 < min_reference_ms
        )
        if use_fallback:
            reference = fallbacks.get(adapter._speaker(item), global_fallback)
        reference_paths.append(reference)
        rows.append({
            "index": index,
            "item": item,
            "text": text,
            "reference": reference,
            "expected_frames": expected_frames(item),
            "language": _language(item),
        })

    codes_by_hash = _reference_codes(reference_paths, runtime=runtime)
    for row in rows:
        digest = _sha256(row["reference"])
        row["reference_sha256"] = digest
        row["reference_codes"] = codes_by_hash[digest]
        row["text_tokens"] = len(
            _PROCESSOR.tokenizer.encode(
                row["text"], add_special_tokens=False
            )
        )
    return rows


def _batch_feature(rows):
    messages = [
        _PROCESSOR.build_user_message(
            text=row["text"],
            reference=[row["reference_codes"]],
            language=row["language"],
            tokens=row["expected_frames"],
        )
        for row in rows
    ]
    return _PROCESSOR([[message] for message in messages], mode="generation")


def _generation_seed(rows, attempt: int = 0) -> int:
    """Return a stable but distinct seed for each isolated retry attempt."""
    row_seed = sum(
        (position + 1) * int(row["index"])
        for position, row in enumerate(rows)
    )
    return (42 + row_seed * 1009 + max(0, int(attempt)) * 1_000_003) % (2**31 - 1)


def _attempt_generate(rows, *, attempt: int = 0):
    import torch
    feature = ids = mask = output = None
    try:
        feature = _batch_feature(rows)
        ids = feature["input_ids"].to("cuda")
        mask = feature["attention_mask"].to("cuda")
        max_tokens = min(
            2048,
            max(256, max(row["expected_frames"] for row in rows) * 2 + 128),
        )
        torch.cuda.synchronize()
        started = time.monotonic()
        seed = _generation_seed(rows, attempt)
        # Isolate sampling state: retries differ, but do not perturb other
        # CUDA/CPU inference users sharing this long-lived worker process.
        devices = [torch.cuda.current_device()] if torch.cuda.is_available() else []
        with torch.random.fork_rng(devices=devices):
            torch.manual_seed(seed)
            with torch.inference_mode(), _stable_attention():
                output = _MODEL.generate(
                    input_ids=ids,
                    attention_mask=mask,
                    max_new_tokens=max_tokens,
                    text_temperature=1.5,
                    text_top_p=1.0,
                    text_top_k=50,
                    audio_temperature=1.7,
                    audio_top_p=0.8,
                    audio_top_k=25,
                    audio_repetition_penalty=1.0,
                )
        torch.cuda.synchronize()
        elapsed = time.monotonic() - started
        if len(output) != len(rows):
            raise RuntimeError(
                f"MOSS output count {len(output)} != batch size {len(rows)}"
            )
        packed = [
            (int(start_length.item()), token_ids.detach().to("cpu").contiguous())
            for start_length, token_ids in output
        ]
        print(
            f"VideoRoll MOSS batch={len(rows)} attempt={attempt + 1} seed={seed} "
            f"elapsed={elapsed:.3f}s tokens={[tuple(tokens.shape) for _, tokens in packed]}",
            flush=True,
        )
        return "ok", packed
    except torch.cuda.OutOfMemoryError as exc:
        return "oom", str(exc).splitlines()[0]
    except (RuntimeError, ValueError, TypeError) as exc:
        message = f"{type(exc).__name__}: {exc}"
        return "error", message[:500]
    finally:
        del feature, ids, mask, output


def _decode_batch(packed, *, keep_codec=False):
    import numpy as np
    import torch

    processor = _ensure_processor()
    started = time.monotonic()
    device = "cpu"
    if _CODEC_DEVICE == "cuda":
        device = "cuda"
    elif torch.cuda.is_available():
        free_bytes, _ = torch.cuda.mem_get_info()
        if free_bytes >= 3 * 1024**3:
            device = "cuda"
    try:
        _move_codec(device)
        decoded = processor.decode(packed)
    except torch.cuda.OutOfMemoryError:
        _move_codec("cpu")
        gc.collect()
        torch.cuda.empty_cache()
        device = "cpu"
        decoded = processor.decode(packed)
    finally:
        if not keep_codec:
            _move_codec("cpu")
    print(f"VideoRoll MOSS timing phase=decode clips={len(packed)} device={device} seconds={time.monotonic()-started:.3f}", flush=True)

    audio = []
    if len(decoded) != len(packed):
        raise RuntimeError(
            f"MOSS decoder returned {len(decoded)} outputs for {len(packed)} inputs"
        )
    for message in decoded:
        if message is None or not message.audio_codes_list:
            audio.append(None)
            continue
        waveform = message.audio_codes_list[0]
        if not isinstance(waveform, torch.Tensor):
            audio.append(None)
            continue
        waveform = waveform.detach().float().cpu().numpy().reshape(-1)
        if (
            waveform.size == 0
            or not np.isfinite(waveform).all()
            or float(np.sqrt(np.mean(waveform.astype(np.float64) ** 2))) <= 0.0001
            or float(np.max(np.abs(waveform))) <= 1e-5
        ):
            audio.append(None)
        else:
            audio.append(waveform)
    return audio


def _save_audio(path: Path, waveform, sample_rate: int) -> None:
    import numpy as np
    import soundfile as sf

    values = np.asarray(waveform, dtype=np.float32).reshape(-1)
    if (
        values.size == 0
        or not np.isfinite(values).all()
        or float(np.sqrt(np.mean(values.astype(np.float64) ** 2))) <= 0.0001
    ):
        raise RuntimeError(f"MOSS generated invalid or silent audio for {path.name}")
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(
        dir=path.parent, prefix=f".{path.name}.", suffix=".tmp", delete=False
    ) as handle:
        temporary = Path(handle.name)
    try:
        sf.write(temporary, values, sample_rate, format="WAV", subtype="PCM_16")
        with temporary.open("rb+") as handle:
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def _retry_single(row, progress):
    import torch
    sample_rate = int(_PROCESSOR.model_config.sampling_rate)
    last_error = "unknown generation failure"
    for attempt in range(3):
        result, value = _attempt_generate([row], attempt=attempt)
        if result == "ok":
            try:
                waveform = _decode_batch(value)[0]
                if waveform is not None:
                    path = progress["path"](row["index"])
                    _save_audio(path, waveform, sample_rate)
                    progress["completed"] += 1
                    callback = progress["callback"]
                    if callback:
                        callback(
                            round(progress["completed"] / progress["total"] * 100),
                            f"Prepared {progress['completed']}/{progress['total']} MOSS TTS clips",
                        )
                    return
                last_error = "decoded waveform was empty or silent"
            except (RuntimeError, ValueError, OSError) as exc:
                last_error = f"{type(exc).__name__}: {exc}"
        else:
            last_error = value
        gc.collect()
        torch.cuda.empty_cache()
        print(
            f"VideoRoll MOSS segment={row['index']} retry={attempt + 1}: {last_error}",
            flush=True,
        )
    raise RuntimeError(
        f"MOSS segment {row['index']} failed after 3 independent attempts: {last_error}"
    )


def _process_chunk(rows, progress, first_result=None):
    import torch
    outcome, value = first_result if first_result is not None else _attempt_generate(rows)
    if outcome != "ok":
        if len(rows) > 1:
            gc.collect()
            torch.cuda.empty_cache()
            midpoint = len(rows) // 2
            print(
                f"VideoRoll MOSS auto-shrink batch={len(rows)} "
                f"to={midpoint}+{len(rows)-midpoint} reason={value}",
                flush=True,
            )
            _process_chunk(rows[:midpoint], progress)
            _process_chunk(rows[midpoint:], progress)
            return
        _retry_single(rows[0], progress)
        return

    try:
        waveforms = _decode_batch(value)
    except (RuntimeError, ValueError, OSError) as exc:
        print(
            f"VideoRoll MOSS batch decode failed; isolating {len(rows)} clips: {exc}",
            flush=True,
        )
        waveforms = [None] * len(rows)

    _commit_waveforms(rows, waveforms, progress)


def _commit_waveforms(rows, waveforms, progress, *, runtime=None):
    save_seconds = callback_seconds = retry_seconds = 0.0
    for row, waveform in zip(rows, waveforms):
        if waveform is None:
            # Only the retry computation needs GPU ownership. Legacy fallback
            # callers already hold the gate; the normal window commits outside.
            tick = time.monotonic()
            gate = _batch_compute(runtime, "retry_single") if runtime is not None else nullcontext()
            with gate:
                _move_codec("cpu")
                _retry_single(row, progress)
            retry_seconds += time.monotonic()-tick
            continue
        path = progress["path"](row["index"])
        tick = time.monotonic()
        _save_audio(path, waveform, int(_PROCESSOR.model_config.sampling_rate))
        elapsed = time.monotonic()-tick
        save_seconds += elapsed
        if elapsed >= 2:
            print(f"VideoRoll MOSS slow waveform save index={row['index']} seconds={elapsed:.3f}", flush=True)
        progress["completed"] += 1
        callback = progress["callback"]
        if callback:
            tick = time.monotonic()
            callback(
                round(progress["completed"] / progress["total"] * 100),
                f"Prepared {progress['completed']}/{progress['total']} MOSS TTS clips",
            )
            elapsed = time.monotonic()-tick
            callback_seconds += elapsed
            if elapsed >= 2:
                print(f"VideoRoll MOSS slow progress callback index={row['index']} seconds={elapsed:.3f}", flush=True)
    print(f"VideoRoll MOSS timing phase=waveform_commit clips={len(rows)} save_seconds={save_seconds:.3f} callback_seconds={callback_seconds:.3f} retry_seconds={retry_seconds:.3f} seconds={save_seconds+callback_seconds+retry_seconds:.3f}", flush=True)


def _decode_window_size() -> int:
    # Bound CPU token buffering and GPU lock duration, and retain an opt-out.
    try:
        return max(1, min(8, int(os.getenv("MOSS_DECODE_WINDOW_BATCHES", "4"))))
    except ValueError:
        return 4


@contextmanager
def _batch_compute(runtime, phase):
    import torch
    from gpu_cooperative import torch_exclusive_dubbing_unit
    queued = time.monotonic()
    with torch_exclusive_dubbing_unit(runtime):
        acquired = time.monotonic()
        peak = {}
        if torch.cuda.is_initialized():
            torch.cuda.reset_peak_memory_stats()
        try:
            yield
        finally:
            if torch.cuda.is_initialized():
                torch.cuda.synchronize()
                peak = {"peak_allocated_mib": torch.cuda.max_memory_allocated()//2**20,
                        "peak_reserved_mib": torch.cuda.max_memory_reserved()//2**20}
                torch.cuda.empty_cache()
                if phase == "generation_unit":
                    _codec_boundary(runtime)
                peak["free_mib"] = torch.cuda.mem_get_info()[0]//2**20
            suffix = "".join(f" {k}={v}" for k,v in peak.items())
            print(f"VideoRoll MOSS timing phase={phase} wait_seconds={acquired-queued:.3f} seconds={time.monotonic()-acquired:.3f}{suffix}", flush=True)
    # Give a waiting ASR admission request a chance at a batch boundary.
    time.sleep(0.025)


def _process_window(runtime, chunks, progress):
    """Generate CPU token packs first; decode a bounded window with one codec
    residency. Preserve existing per-clip atomic checkpoints and OOM recovery."""
    prepared = []
    for rows in chunks:
        with _batch_compute(runtime, "generation_unit"):
            outcome, packed = _attempt_generate(rows)
            if outcome == "oom" and _CODEC_DEVICE == "cuda":
                # Preserve full batch on first recovery: release optional codec,
                # then use the existing recursive split only if still necessary.
                import torch
                _move_codec("cpu")
                gc.collect()
                torch.cuda.empty_cache()
                outcome, packed = _attempt_generate(rows)
            if outcome == "ok":
                prepared.append((rows, packed))
            else:
                # Reuse existing recursive split and independent retry path.
                _process_chunk(rows, progress, (outcome, packed))
    if not prepared:
        return
    decoded = []
    with _batch_compute(runtime, "decode_window"):
        try:
            for rows, packed in prepared:
                try:
                    waveforms = _decode_batch(packed, keep_codec=True)
                except (RuntimeError, ValueError, OSError) as exc:
                    print(f"VideoRoll MOSS decode window recovery: {exc}", flush=True)
                    _move_codec("cpu")
                    waveforms = [None] * len(rows)
                decoded.append((rows, waveforms))
        finally:
            _codec_boundary(runtime)
    # The waveforms are CPU arrays. Disk fsync and database callbacks must
    # never hold exclusive GPU compute admission for successful batches.
    for rows, waveforms in decoded:
        _commit_waveforms(rows, waveforms, progress, runtime=runtime)


def generate_moss(
    runtime: Path,
    translation_file: Path,
    vocals_dir: Path,
    session: Path,
    progress_callback=None,
    *,
    original_vocals_file: Path | None = None,
):
    from backend.app.adapters import voxcpm as adapter
    from gpu_cooperative import torch_exclusive_dubbing_unit

    import soundfile as sf
    import torch

    global _RUNTIME
    _RUNTIME = Path(runtime)
    output = session / "segments" / "tts"
    output.mkdir(parents=True, exist_ok=True)
    items = json.loads(translation_file.read_text(encoding="utf-8"))["translation"]
    total = len(items)

    def path(index):
        return output / f"{index:04d}.wav"

    def valid_existing(file, *, require_voice=False):
        try:
            info = sf.info(file)
            if info.frames <= 0 or info.samplerate <= 0 or file.stat().st_size <= 44:
                return False
            if not require_voice:
                return True
            import numpy as np
            with sf.SoundFile(file) as audio_file:
                values = audio_file.read(dtype="float32", always_2d=True)
            if values.size == 0 or not np.isfinite(values).all():
                return False
            rms = float(np.sqrt(np.mean(values.astype(np.float64) ** 2)))
            peak = float(np.max(np.abs(values)))
            return rms > 0.0001 and peak > 1e-5
        except (OSError, RuntimeError, ValueError):
            return False

    if total == 0:
        if progress_callback:
            progress_callback(100, "No MOSS TTS clips to generate")
        return output
    if any(adapter.is_original_audio(item) for item in items) and original_vocals_file is None:
        raise ValueError("original_vocals_file is required for original audio items")

    completed = 0
    for index, item in enumerate(items, start=1):
        target = path(index)
        if adapter.is_original_audio(item):
            if not valid_existing(target):
                adapter._write_original_target_audio(target, item, original_vocals_file)
            completed += 1
        elif valid_existing(target, require_voice=True):
            completed += 1

    pending = [
        (index, item)
        for index, item in enumerate(items, start=1)
        if not adapter.is_original_audio(item) and not valid_existing(path(index), require_voice=True)
    ]
    if not pending:
        if progress_callback:
            progress_callback(100, f"Prepared {total}/{total} MOSS TTS clips")
        return output

    auto_batch, batch_size = options(runtime)
    min_reference_ms = int(os.getenv("MOSS_MIN_REFERENCE_MS", "1200"))
    # Acquire the allocation lease before compute admission; Demucs may
    # retain GPU buffers while it is between individual shared compute units.
    acquire_memory_lease(runtime)
    with _LOCK:
        started = time.monotonic()
        try:
            pending_indices = {index for index, _ in pending}
            with _batch_compute(runtime, "ensure_processor"):
                _ensure_processor()
            rows = _build_rows(adapter, items, vocals_dir, min_reference_ms,
                               pending_indices, runtime=runtime)
            with _batch_compute(runtime, "ensure_model"):
                retry_load = False
                try:
                    _ensure_model()
                except torch.cuda.OutOfMemoryError:
                    if _CODEC_DEVICE != "cuda":
                        raise
                    retry_load = True
                if retry_load:
                    # Release exception traceback before reclaiming allocations.
                    _move_codec("cpu")
                    gc.collect()
                    torch.cuda.empty_cache()
                    _ensure_model()
                _codec_boundary(runtime)
            progress = {
                "path": path,
                "total": total,
                "completed": completed,
                "callback": progress_callback,
            }
            print(
                f"VideoRoll MOSS TTS batching auto={auto_batch} "
                f"max_batch={batch_size} pending={len(rows)}",
                flush=True,
            )
            chunks = list(groups(rows, batch_size))
            window = _decode_window_size()
            for offset in range(0, len(chunks), window):
                _process_window(runtime, chunks[offset:offset+window], progress)
        except BaseException:
            with torch_exclusive_dubbing_unit(runtime):
                release_moss(keep_cpu_cache=True)
            raise
        finally:
            if _CODEC_DEVICE == "cuda":
                with torch_exclusive_dubbing_unit(runtime):
                    _move_codec("cpu")
            if os.getenv("VIDEOROLL_YOUDUB_RESIDENT", "0") != "1":
                with torch_exclusive_dubbing_unit(runtime):
                    release_moss()
            print(f"VideoRoll MOSS timing phase=tts_total seconds={time.monotonic()-started:.3f}", flush=True)
    return output


def install(runtime: Path) -> None:
    from backend.app.adapters import voxcpm as adapter

    if getattr(adapter.generate_tts, "_videoroll_moss_dispatch", False):
        return
    original = adapter.generate_tts

    def generate(
        translation_file,
        vocals_dir,
        session,
        progress_callback=None,
        *,
        original_vocals_file=None,
    ):
        provider = os.getenv("VIDEOROLL_ACTIVE_TTS_PROVIDER", "voxcpm2")
        if provider != "moss-tts":
            return original(
                translation_file,
                vocals_dir,
                session,
                progress_callback,
                original_vocals_file=original_vocals_file,
            )
        return generate_moss(
            runtime,
            translation_file,
            vocals_dir,
            session,
            progress_callback,
            original_vocals_file=original_vocals_file,
        )

    generate._videoroll_moss_dispatch = True
    adapter.generate_tts = generate
