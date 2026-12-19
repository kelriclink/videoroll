#!/usr/bin/env python3
"""Isolated Whisper encoder benchmark; never touches task/model configuration.

Use the installed OpenVINO Python runtime. GPU runs require an explicit DRM
memory statistic path and an absolute local-memory ceiling. Synthetic Mel
inputs test tensor parity and throughput, NOT transcription accuracy.
"""
import argparse
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def local_bytes(path):
    raw = path.read_text()
    match = re.search(r"(?ms)^local0:.*?^\s*usage:\s*(\d+)", raw)
    if not match:
        raise RuntimeError("missing local0 usage in DRM memory statistics")
    return int(match.group(1))


def benchmark(args):
    import numpy as np
    import openvino as ov

    core = ov.Core()
    model = core.read_model(args.model / "openvino_encoder_model.xml")
    batch = args.child_batch
    model.reshape({0: [batch, 128, 3000]})
    shape = [int(n) for n in model.output(0).shape]
    if shape != [batch, 1500, 1280]:
        raise RuntimeError(f"unexpected output shape: {shape}")
    # Distinct deterministic inputs detect accidental cross-lane mixing.
    mel = np.random.default_rng(42).normal(0, 0.5, (args.reference_batch, 128, 3000)).astype(np.float32)
    data = mel[:batch]
    start = time.perf_counter()
    compiled = core.compile_model(model, args.device, {"PERFORMANCE_HINT": "LATENCY", "NUM_STREAMS": "1"})
    compile_seconds = time.perf_counter() - start
    req = compiled.create_infer_request()
    def infer():
        req.infer({0: data})
        return req.get_output_tensor(0).data
    infer()
    elapsed = []
    for _ in range(args.runs):
        start = time.perf_counter()
        output = infer()
        elapsed.append(time.perf_counter() - start)
    if not np.isfinite(output).all():
        raise RuntimeError("non-finite encoder output")
    reference = args.reference
    output = output.copy()
    if batch == 1:
        refs = []
        for sample in mel:
            req.infer({0: sample[None, ...]})
            refs.append(req.get_output_tensor(0).data[0].copy())
        np.save(reference, np.stack(refs))
    baseline = np.load(reference)[:batch]
    diff = output.astype(np.float32) - baseline.astype(np.float32)
    seconds = statistics.median(elapsed)
    print(json.dumps({"batch": batch, "compile_s": compile_seconds, "median_s": seconds,
                      "clips_per_second": batch / seconds, "encoder_audio_seconds_per_second": 30 * batch / seconds,
                      "output_shape": shape, "max_abs_diff": float(np.max(np.abs(diff))),
                      "rmse": float(np.sqrt(np.mean(diff**2)))}, allow_nan=False), flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--model", type=Path, required=True)
    p.add_argument("--device", default="GPU.0")
    p.add_argument("--batches", nargs="+", type=int, default=[1, 2, 4, 8])
    p.add_argument("--runs", type=int, default=3)
    p.add_argument("--memory-stat", type=Path)
    p.add_argument("--max-vram-gib", type=float, default=5.5)
    p.add_argument("--timeout", type=int, default=180)
    p.add_argument("--shape-only", action="store_true", help="validate the real model graph without compiling or allocating accelerator memory")
    p.add_argument("--max-baseline-gib", type=float, default=1.0)
    p.add_argument("--reference-batch", type=int, default=8, help=argparse.SUPPRESS)
    p.add_argument("--child-batch", type=int, help=argparse.SUPPRESS)
    p.add_argument("--reference", type=Path, help=argparse.SUPPRESS)
    args = p.parse_args()
    if args.child_batch:
        benchmark(args)
        return
    if args.batches[0] != 1 or any(b not in (1, 2, 4, 8) for b in args.batches) or args.runs < 1:
        p.error("batches must start with 1 and use 1/2/4/8; runs must be positive")
    if args.shape_only:
        import openvino as ov
        core = ov.Core()
        for batch in args.batches:
            model = core.read_model(args.model / "openvino_encoder_model.xml")
            model.reshape({0: [batch, 128, 3000]})
            shape = [int(n) for n in model.output(0).shape]
            if shape != [batch, 1500, 1280]:
                raise RuntimeError(f"unexpected output shape: {shape}")
            print(json.dumps({"batch": batch, "input_shape": [batch, 128, 3000], "output_shape": shape, "shape_only": True}), flush=True)
        return 0
    if args.device.upper().startswith("GPU") and not args.memory_stat:
        p.error("GPU benchmark requires --memory-stat")
    limit = int(args.max_vram_gib * 1024**3)
    if args.memory_stat and local_bytes(args.memory_stat) > min(limit, int(args.max_baseline_gib * 1024**3)):
        p.error("GPU is not idle enough for an isolated benchmark")
    with tempfile.TemporaryDirectory(prefix="videoroll-ov-encoder-") as tmp:
        root = Path(tmp)
        for batch in args.batches:
            command = [sys.executable, __file__, "--model", str(args.model), "--device", args.device,
                       "--runs", str(args.runs), "--child-batch", str(batch), "--reference-batch", str(max(args.batches)),
                       "--reference", str(root / "ref.npy")]
            with (root / "out").open("w+") as out, (root / "err").open("w+") as err:
                start = time.monotonic()
                peak = 0
                failure = None
                child = subprocess.Popen(command, stdout=out, stderr=err)
                try:
                    while child.poll() is None:
                        if args.memory_stat:
                            peak = max(peak, local_bytes(args.memory_stat))
                            if peak > limit:
                                failure = "local GPU memory ceiling exceeded"
                                break
                        if time.monotonic() - start > args.timeout:
                            failure = "benchmark timeout"
                            break
                        time.sleep(0.1)
                finally:
                    if child.poll() is None:
                        child.kill()
                    child.wait()
                out.seek(0); err.seek(0)
                if failure or child.returncode != 0:
                    print(json.dumps({"batch": batch, "error": failure or "child failed", "exit": child.returncode,
                                      "peak_local_gib": peak / 1024**3, "stderr": err.read()[-1500:]}), flush=True)
                    return 2
                row = json.loads(out.read().strip().splitlines()[-1])
                row["peak_local_gib"] = peak / 1024**3 if args.memory_stat else None
                print(json.dumps(row), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
