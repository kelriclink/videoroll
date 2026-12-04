"""Build and validate an immutable, derived FP16 checkpoint for V100.

Original model files remain authoritative for task pinning. No network access,
quantization, changes to model code, or changes to the codec precision.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile
import time

DEFAULT_CACHE = "/ISSD/videoroll-model-cache/moss-tts-v1.5-fp16"
MARKER = ".videoroll-fp16-cache.json"
SCHEMA = 1


def _stat(path: Path):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Not a regular checkpoint file: {path.name}")
    s = path.stat()
    return [s.st_size, s.st_mtime_ns]


def source_identity(source: Path):
    source = source.resolve(strict=True)
    index = json.loads((source / "model.safetensors.index.json").read_text())
    shards = sorted(set(index["weight_map"].values()))
    if not shards or any(Path(n).name != n or not n.endswith(".safetensors") for n in shards):
        raise ValueError("Invalid model shard index")
    small = {}
    for p in sorted(source.iterdir()):
        if p.is_file() and p.suffix in (".json", ".py", ".jinja", ".txt"):
            _stat(p)
            small[p.name] = hashlib.sha256(p.read_bytes()).hexdigest()
    return {"source": str(source), "shards": {n: _stat(source / n) for n in shards},
            "small": small}


def cache_path():
    return Path(os.getenv("MOSS_TTS_FP16_CACHE_DIR", DEFAULT_CACHE))


def validated_cache(source: Path, target: Path | None = None):
    if os.getenv("MOSS_TTS_FP16_CACHE", "1") == "0":
        return None
    target = cache_path() if target is None else target
    try:
        if target.is_symlink() or not target.is_dir():
            return None
        manifest = json.loads((target / MARKER).read_text())
        identity = source_identity(source)
        if manifest["schema"] != SCHEMA or manifest["source_identity"] != identity:
            return None
        if set(manifest["files"]) != set(identity["shards"]) | set(identity["small"]):
            return None
        for name, stat in manifest["files"].items():
            if _stat(target / name) != stat:
                return None
        for name, digest in identity["small"].items():
            if hashlib.sha256((target / name).read_bytes()).hexdigest() != digest:
                return None
        return target
    except (OSError, ValueError, KeyError, TypeError):
        return None


def prefetch_checkpoint(source: Path, *, budget_mib: int = 256) -> int:
    """Bounded, nonblocking kernel readahead advice, not a second model copy.

    Skip under memory or I/O pressure. Only use a validated derived cache;
    do not fill RAM with an entire 16-GiB checkpoint during separation.
    """
    if not hasattr(os, "posix_fadvise") or not hasattr(os, "POSIX_FADV_WILLNEED"):
        return 0
    if os.getenv("MOSS_TTS_IO_PREFETCH", "1") == "0":
        return 0
    try:
        mem = dict(line.split(":", 1) for line in Path("/proc/meminfo").read_text().splitlines())
        if int(mem["MemAvailable"].split()[0]) < 12 * 1024**2:
            return 0
        pressure = Path("/proc/pressure/io").read_text().splitlines()[0]
        avg10 = float(next(x.split("=")[1] for x in pressure.split() if x.startswith("avg10=")))
        if avg10 >= 5.0:
            return 0
        target = validated_cache(source)
        if target is None:
            return 0
        shards = sorted(target.glob("model-*.safetensors"))
        if not shards:
            return 0
        each = max(0, min(256, budget_mib)) * 1024**2 // len(shards)
        advised = 0
        for shard in shards:
            length = min(each, shard.stat().st_size)
            if length <= 0:
                continue
            fd = os.open(shard, os.O_RDONLY | os.O_CLOEXEC)
            try:
                os.posix_fadvise(fd, 0, length, os.POSIX_FADV_WILLNEED)
                advised += length
            finally:
                os.close(fd)
        return advised
    except (OSError, ValueError, KeyError, IndexError, StopIteration):
        return 0


def build(source: Path, target: Path):
    import gc
    import torch
    from safetensors import safe_open
    from safetensors.torch import save_file

    source = source.resolve(strict=True)
    target = target.absolute()
    identity = source_identity(source)
    if validated_cache(source, target):
        print(f"FP16_CACHE_REUSED {target}", flush=True)
        return
    if target.exists() or target.is_symlink():
        raise FileExistsError(f"Existing invalid cache must be moved aside: {target}")
    target.parent.mkdir(parents=True, exist_ok=True)
    temp = Path(tempfile.mkdtemp(prefix=".moss-fp16-building-", dir=target.parent))
    torch.set_num_threads(8)
    start = time.monotonic()
    try:
        for name in identity["small"]:
            shutil.copy2(source / name, temp / name)
        for name in identity["shards"]:
            t = time.monotonic()
            weights = {}
            with safe_open(str(source / name), framework="pt", device="cpu") as reader:
                metadata = reader.metadata()
                for key in reader.keys():
                    tensor = reader.get_tensor(key)
                    if tensor.dtype not in (torch.bfloat16, torch.float16):
                        raise ValueError(f"Unexpected dtype {key}: {tensor.dtype}")
                    weights[key] = tensor.to(torch.float16).contiguous()
                del tensor
            save_file(weights, str(temp / name), metadata=metadata)
            # Read back every converted tensor before publishing the shard.
            with safe_open(str(temp / name), framework="pt", device="cpu") as reader:
                if set(reader.keys()) != set(weights):
                    raise ValueError("Checkpoint keys changed")
                for key, value in weights.items():
                    actual = reader.get_tensor(key)
                    if actual.dtype != torch.float16 or actual.shape != value.shape or not torch.equal(actual.view(torch.int16), value.view(torch.int16)):
                        raise ValueError(f"FP16 cache verification failed: {key}")
                del actual, value
            del weights
            gc.collect()
            print(f"FP16_SHARD_VERIFIED {name} seconds={time.monotonic()-t:.2f}", flush=True)
        if source_identity(source) != identity:
            raise RuntimeError("Source checkpoint changed during conversion")
        files = {n: _stat(temp / n) for n in sorted(set(identity["small"]) | set(identity["shards"]))}
        (temp / MARKER).write_text(json.dumps({"schema": SCHEMA, "source_identity": identity,
                                              "files": files}, sort_keys=True))
        for p in temp.iterdir():
            p.chmod(0o644)
        temp.chmod(0o755)
        if target.exists() or target.is_symlink():
            raise FileExistsError(target)
        os.rename(temp, target)
        assert validated_cache(source, target) == target
        print(f"FP16_CACHE_READY {target} seconds={time.monotonic()-start:.2f}", flush=True)
    finally:
        if temp.exists():
            shutil.rmtree(temp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("--target", type=Path, default=cache_path())
    args = parser.parse_args()
    build(args.source, args.target)
