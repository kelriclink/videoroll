#!/usr/bin/env python3
"""Explicit, isolated V100 benchmark for the production MOSS adapter.

Requires existing local weights and reference manifest. Never edits a queue,
production runtime or production configuration. The operator must allocate the
GPU first. Report generation and decoding separately; repeated reference rows
are a synthetic throughput benchmark, not an end-to-end video benchmark.
"""
from __future__ import annotations

import argparse
import gc
import json
import os
from pathlib import Path
import select
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))


def event(name, **values):
    print(json.dumps({"event": name, **values}, ensure_ascii=False), flush=True)


def demucs_child(runtime: Path, audio: Path):
    import soundfile as sf
    import torch
    from gpu_cooperative import moss_demucs_memory, torch_dubbing_unit, torch_stream_dubbing_unit
    sys.path.insert(0, str(REPO / "vendor/youdub_webui/submodule/demucs"))
    from demucs.api import Separator

    x, sr = sf.read(str(audio), dtype="float32", always_2d=True)
    x = torch.from_numpy(x.T.copy())
    if x.shape[0] == 1:
        x = x.repeat(2, 1)
    event("demucs_waiting")
    with moss_demucs_memory(runtime):
        event("demucs_admitted")
        t = time.monotonic()
        with torch_dubbing_unit(runtime):
            sep = Separator(model="htdemucs_ft", device="cuda", shifts=3, progress=False)
        _, stems = sep.separate_tensor(x, sr=sr,
            compute_gate=lambda: torch_stream_dubbing_unit(runtime), ensemble_workers=2)
        torch.cuda.synchronize()
        assert "vocals" in stems and stems["vocals"].numel() > 0
        assert torch.isfinite(stems["vocals"]).all()
        event("demucs_pass", seconds=round(time.monotonic()-t, 3),
              peak_reserved_mib=round(torch.cuda.max_memory_reserved()/2**20),
              stems=sorted(stems))
        del stems, sep
        gc.collect()
        torch.cuda.empty_cache()
        torch.cuda.synchronize()


def frame_send(proc, request):
    data = json.dumps(request).encode()
    proc.stdin.write(struct.pack(">I", len(data)) + data)
    proc.stdin.flush()


def frame_read(proc, timeout=180):
    if not select.select([proc.stdout], [], [], timeout)[0]:
        raise TimeoutError("ASR response deadline")
    header = proc.stdout.read(4)
    if len(header) != 4:
        raise RuntimeError("ASR process disconnected")
    size = struct.unpack(">I", header)[0]
    if not 0 < size <= 12*1024*1024:
        raise RuntimeError("ASR response size invalid")
    result = json.loads(proc.stdout.read(size))
    if not result.get("ok"):
        raise RuntimeError("ASR response: " + str(result.get("error")))
    return result["result"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixtures", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--demucs-child", type=Path)
    parser.add_argument("--startup-only", action="store_true")
    parser.add_argument("--co-resident", action="store_true", help="Keep the codec on GPU during generation and decode; test adaptive eviction before ASR")
    parser.add_argument("--sweep-only", action="store_true", help="Stop after batch throughput sweep, without Demucs or ASR")
    parser.add_argument("--skip-demucs", action="store_true", help="Stop after ASR overlap validation")
    parser.add_argument("--decode-window-ab", action="store_true",
                        help="Compare identical CPU token packs with per-batch and window-resident codec")
    parser.add_argument("--window-batches", type=int, choices=range(2, 9), default=4)
    args = parser.parse_args()
    runtime = args.runtime.resolve()
    if not runtime.name.startswith("moss-v100-"):
        raise ValueError("isolated runtime must start with moss-v100-")
    runtime.mkdir(parents=True, exist_ok=True)
    for name in ("VIDEOROLL_V2_CUDA_ASR_OVERLAP", "VIDEOROLL_V2_CUDA_ASR_ADAPTIVE",
                 "VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL"):
        os.environ[name] = "1"
    os.environ["VIDEOROLL_YOUDUB_RUNTIME"] = str(runtime)
    if args.demucs_child:
        demucs_child(runtime, args.demucs_child)
        return

    import numpy as np
    import torch
    import moss_tts_batch as moss
    from gpu_cooperative import torch_exclusive_dubbing_unit
    assert torch.cuda.is_available()
    assert torch.cuda.get_device_properties(0).total_memory >= 30*2**30
    manifest = json.loads((args.fixtures / "manifest.json").read_text())
    refs = [args.fixtures / f"ref8-{row['segment']}.wav" for row in manifest]
    assert len(refs) >= 3 and all(p.is_file() for p in refs)
    def memory():
        torch.cuda.synchronize()
        return dict(free_mib=round(torch.cuda.mem_get_info()[0]/2**20),
                    allocated_mib=round(torch.cuda.memory_allocated()/2**20),
                    reserved_mib=round(torch.cuda.memory_reserved()/2**20))

    def rows_for(n):
        return [dict(base[i % len(base)], index=i+1) for i in range(n)]

    def generate(n, label):
        data = rows_for(n)
        torch.cuda.empty_cache()
        torch.cuda.reset_peak_memory_stats()
        t = time.monotonic()
        effective, packed = [], []
        def attempt(group):
            state, value = moss._attempt_generate(group)
            if state == "oom" and len(group) > 1:
                gc.collect()
                torch.cuda.empty_cache()
                middle = len(group)//2
                attempt(group[:middle])
                attempt(group[middle:])
                return
            if state != "ok":
                raise RuntimeError(f"MOSS {label} generation: {state}: {value}")
            effective.append(len(group))
            packed.extend(value)
        if args.co_resident:
            moss._move_codec("cuda")
        attempt(data)
        elapsed = time.monotonic()-t
        gen_peak = torch.cuda.max_memory_reserved()
        target = sum((manifest[i % len(manifest)]["end_time"] -
                      manifest[i % len(manifest)]["start_time"])/1000 for i in range(n))
        event("moss_generation", label=label, requested_batch=n, effective_groups=effective,
              seconds=round(elapsed, 3), target_audio_seconds=round(target, 3),
              target_throughput_x=round(target/elapsed, 3),
              peak_reserved_mib=round(gen_peak/2**20))
        # Decode in bounded groups, measure actual output and validate every clip.
        torch.cuda.empty_cache()
        t = time.monotonic()
        audio_seconds = 0
        for i in range(0, len(packed), 4):
            waveforms = moss._decode_batch(packed[i:i+4], keep_codec=args.co_resident)
            assert len(waveforms) == len(packed[i:i+4])
            for wav in waveforms:
                assert wav is not None and len(wav) and np.isfinite(wav).all()
                audio_seconds += len(wav) / moss._PROCESSOR.model_config.sampling_rate
        decode = time.monotonic()-t
        event("moss_decoded", label=label, valid_clips=len(packed),
              audio_seconds=round(audio_seconds, 3), decode_seconds=round(decode, 3),
              end_to_end_throughput_x=round(audio_seconds/(elapsed+decode), 3),
              peak_reserved_mib=round(torch.cuda.max_memory_reserved()/2**20))
        del packed
        gc.collect()
        torch.cuda.empty_cache()

    asr = demucs = None
    try:
        moss.acquire_memory_lease(runtime)
        with torch_exclusive_dubbing_unit(runtime):
            start = time.monotonic()
            moss._ensure_processor()
            event("processor_ready", seconds=round(time.monotonic()-start, 3))
            # The outer gate is already held; the first reference encode avoids a
            # nested lock. The separate persistent-cache tests cover restarts.
            codes = moss._reference_codes(refs)
            if args.co_resident:
                moss._move_codec("cuda")
            base = [{"text": r["dst"], "reference_codes": codes[moss._sha256(p)],
                     "language": "Chinese", "expected_frames": moss.expected_frames(r),
                     "text_tokens": len(moss._PROCESSOR.tokenizer.encode(r["dst"], add_special_tokens=False))}
                    for r,p in zip(manifest,refs)]
            t = time.monotonic()
            moss.load_moss(runtime)
            event("cold_model_loaded", seconds=round(time.monotonic()-t, 3), **memory())
            if args.decode_window_ab:
                # Both arms decode identical generated tokens. Reuse the same
                # model and references; alternate arm order to reduce warm-cache bias.
                packs = []
                for offset in range(args.window_batches):
                    rows = rows_for(16)
                    for index, row in enumerate(rows):
                        row["index"] = offset * 16 + index + 1
                    outcome, packed = moss._attempt_generate(rows)
                    if outcome != "ok":
                        raise RuntimeError(f"window A/B generation {outcome}: {packed}")
                    packs.append(packed)
                for repeat, order in enumerate(((False, True), (True, False)), 1):
                    for keep in order:
                        moss._move_codec("cpu")
                        torch.cuda.empty_cache()
                        torch.cuda.reset_peak_memory_stats()
                        started = time.monotonic()
                        clips = 0
                        audio_seconds = 0.
                        try:
                            for packed in packs:
                                waveforms = moss._decode_batch(packed, keep_codec=keep)
                                for waveform in waveforms:
                                    assert waveform is not None and len(waveform)
                                    assert np.isfinite(waveform).all()
                                    clips += 1
                                    audio_seconds += len(waveform) / moss._PROCESSOR.model_config.sampling_rate
                        finally:
                            moss._move_codec("cpu")
                        torch.cuda.synchronize()
                        elapsed = time.monotonic() - started
                        event("decode_window_ab", repeat=repeat,
                              mode="window" if keep else "per_batch",
                              batches=len(packs), clips=clips,
                              audio_seconds=round(audio_seconds,3), seconds=round(elapsed,3),
                              peak_reserved_mib=round(torch.cuda.max_memory_reserved()/2**20))
                moss.release_moss()
                event("decode_window_ab_pass", **memory())
                return
            for n in ((16,) if args.startup_only else (16,24,32)):
                generate(n, f"batch{n}")
            if args.sweep_only:
                moss.release_moss()
                event("sweep_pass", **memory())
                return
            if args.co_resident:
                event("co_resident_before_asr", **memory())
                # The ASR cold model needs 10,000 MiB. Simulate a pending
                # admission here, matching the production boundary policy.
                from unittest.mock import patch
                os.environ["MOSS_CODEC_RESIDENCY"] = "adaptive"
                with patch.object(moss, "_asr_waiting", return_value=True):
                    moss._codec_boundary(runtime)
                event("co_resident_asr_admission", codec_device=moss._CODEC_DEVICE, **memory())
            if args.startup_only:
                before = memory()
                assert moss.release_moss(keep_cpu_cache=True)
                event("startup_test_release", before=before, after=memory())
        if args.startup_only:
            moss.acquire_memory_lease(runtime)
            with torch_exclusive_dubbing_unit(runtime):
                t = time.monotonic()
                moss.load_moss(runtime)
                event("warm_reload", seconds=round(time.monotonic()-t,3), **memory())
                generate(1, "reload_validation")
                moss.release_moss()
            event("startup_test_pass", **memory())
            return

        audio16 = runtime / "asr.wav"
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-i", str(refs[0]),
                        "-ac", "1", "-ar", "16000", str(audio16)], check=True)
        asr_env = os.environ.copy()
        asr_env.update(VIDEOROLL_CUDA_ASR_MODEL_ROOT="/DATA/videoroll/data/models/whisper",
                       VIDEOROLL_CUDA_ASR_GPU_LOCK=str(runtime / ".videoroll-native-gpu.lock"),
                       VIDEOROLL_CUDA_ASR_OVERLAP="1", VIDEOROLL_CUDA_ASR_ADAPTIVE="1")
        libroot = Path("/DATA/youdub-runtime/venv/lib/python3.12/site-packages/nvidia")
        asr_env["LD_LIBRARY_PATH"] = ":".join(str(libroot / sub / "lib") for sub in
                                              ("cublas", "cudnn", "cuda_runtime", "nvjitlink"))
        with torch_exclusive_dubbing_unit(runtime):
            asr = subprocess.Popen(["/DATA/videoroll-cuda-asr/venv/bin/python", "-u",
                                    str(HERE / "cuda_asr.py"), "--serve"],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=asr_env)
            frame_send(asr, {"kind":"asr","engine":"cuda-whisper",
                       "model_path":str(Path(asr_env["VIDEOROLL_CUDA_ASR_MODEL_ROOT"])/"large-v3"),
                       "audio":str(audio16),"compute_type":"float16","device_index":0,
                       "language":"en","num_beams":1,"batch_size":4,"retry_low_confidence":False,
                       "vad_enabled":False})
            time.sleep(1.5)
            assert not select.select([asr.stdout], [], [], 0)[0], "ASR bypassed exclusive compute fence"
            event("asr_waits_for_moss_compute")
        result = frame_read(asr)
        segments = result.get("segments", [])
        assert segments, "ASR returned no speech segments"
        event("asr_with_moss_resident", segment_count=len(segments), **memory())
        with torch_exclusive_dubbing_unit(runtime):
            generate(8, "batch8_with_asr_resident")

        if args.skip_demucs:
            frame_send(asr, {"kind":"unload"})
            event("asr_unload", result=frame_read(asr))
            asr.stdin.close()
            asr.wait(timeout=15)
            asr = None
            moss.release_moss()
            event("asr_overlap_pass", **memory())
            return

        # Demucs must wait for the allocation lease, not merely for CUDA kernels.
        demucs = subprocess.Popen([sys.executable, "-u", __file__, "--fixtures", str(args.fixtures),
                                    "--runtime", str(runtime), "--demucs-child", str(refs[0])],
                                   stdout=subprocess.PIPE, text=True)
        line = demucs.stdout.readline()
        assert "demucs_waiting" in line, line
        print(line, end="", flush=True)
        assert not select.select([demucs.stdout], [], [], 1.5)[0], "Demucs bypassed MOSS memory lease"
        event("demucs_waits_for_moss_residency")
        before = memory()
        with torch_exclusive_dubbing_unit(runtime):
            assert moss.release_moss(keep_cpu_cache=True)
        after = memory()
        assert not moss.is_loaded() and moss._PROCESSOR is not None and moss._REFERENCE_CACHE
        assert after["allocated_mib"] < 1024
        event("idle_release", before=before, after=after,
              reclaimed_allocated_mib=before["allocated_mib"]-after["allocated_mib"],
              cached_references=len(moss._REFERENCE_CACHE))
        out, _ = demucs.communicate(timeout=180)
        print(out, end="", flush=True)
        assert demucs.returncode == 0 and "demucs_pass" in out
        demucs = None
        frame_send(asr, {"kind":"unload"})
        event("asr_unload", result=frame_read(asr))
        asr.stdin.close()
        asr.wait(timeout=15)
        asr = None
        moss.acquire_memory_lease(runtime)
        with torch_exclusive_dubbing_unit(runtime):
            t = time.monotonic()
            moss.load_moss(runtime)
            event("warm_reload", seconds=round(time.monotonic()-t,3), **memory())
            generate(1, "reload_validation")
            moss.release_moss()
        event("integration_pass", **memory())
    finally:
        for child in (asr, demucs):
            if child is not None and child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
        moss.release_moss()


if __name__ == "__main__":
    main()
