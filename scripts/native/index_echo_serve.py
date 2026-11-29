#!/usr/bin/env python3
"""Load the official S2ST export without altering its downloaded files.

Volta uses FP16 for the speech translator, eager/torch attention, and
keeps the official CosyVoice3 FP32 compatibility path. This adapter does
not assert model compatibility: run real speech acceptance before enabling.
"""
import argparse
import os
import sys
import time
from pathlib import Path


MODEL_REVISIONS = {
    "2B": "b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea",
    "9B": "71baf9657268d85049409c857c4a977196ec8bfd",
}


def selected_model(model_dir, revision, selection_file=None):
    """Return the effective local export and immutable revision, without CUDA."""
    if selection_file is None:
        return model_dir, revision
    try:
        selected = Path(selection_file).read_text().strip()
    except FileNotFoundError:
        return model_dir, revision
    if selected not in MODEL_REVISIONS:
        raise ValueError("invalid Index-Echo model selection")
    return model_dir.parent / f"Index-Echo-S2ST-{selected}", MODEL_REVISIONS[selected]


def main():
    started = time.monotonic()
    parser = argparse.ArgumentParser()
    parser.add_argument("--model-dir", required=True, type=Path)
    parser.add_argument("--upstream", required=True, type=Path)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--port", type=int, default=8094)
    parser.add_argument("--device", default="0")
    parser.add_argument("--direct-gpu-load", action="store_true",
                        help="Load translator weights directly on CUDA to avoid a full CPU copy")
    args = parser.parse_args()
    try:
        args.model_dir, args.revision = selected_model(
            args.model_dir, args.revision, os.environ.get("INDEX_ECHO_SELECTION_FILE"))
    except ValueError as exc:
        parser.error(str(exc))
    if args.revision == MODEL_REVISIONS["9B"]:
        args.direct_gpu_load = True
    model = args.model_dir.resolve(strict=True)
    upstream = args.upstream.resolve(strict=True)
    if not (model / "modeling_dubbing.py").is_file():
        parser.error("official model export missing")
    if not (upstream / "deploy/serve_s2st.py").is_file():
        parser.error("official S2ST service missing")
    if len(args.revision) != 40 or any(c not in "0123456789abcdef" for c in args.revision):
        parser.error("model revision must be an immutable commit SHA")
    os.environ["CUDA_VISIBLE_DEVICES"] = args.device
    os.environ["DUBBING_HOME"] = str(model)
    os.environ["HF_HUB_OFFLINE"] = "1"
    os.environ["TRANSFORMERS_OFFLINE"] = "1"
    sys.path[:0] = [str(model / "code/stlm"), str(model), str(upstream / "deploy")]

    import torch
    if not torch.cuda.is_available():
        raise RuntimeError("CUDA is not available")
    major, minor = torch.cuda.get_device_capability(0)
    if f"sm_{major}{minor}" not in torch.cuda.get_arch_list():
        raise RuntimeError("installed PyTorch wheel does not include GPU architecture")
    dtype = torch.float16 if major < 8 else torch.bfloat16
    if major < 8:
        # Do not globally replace torch.bfloat16; only the translator
        # constructor is adapted. The bundled CV3 patch retains FP32.
        from audio_model import Qwen35AudioForCausalLM
        original_init = Qwen35AudioForCausalLM.__init__

        def volta_init(self, *a, **kw):
            import inspect
            bound = inspect.signature(original_init).bind(self, *a, **kw)
            bound.arguments["dtype"] = dtype
            if not args.direct_gpu_load:
                original_init(*bound.args, **bound.kwargs)
                return
            from transformers import AutoModelForCausalLM
            # Scope the device map to the translator constructor; CV3 keeps
            # its proven FP32 loading path. A whole-GPU map does not offload.
            original_descriptor = AutoModelForCausalLM.__dict__.get("from_pretrained")
            original_from_pretrained = AutoModelForCausalLM.from_pretrained

            def direct_load(cls, path, *pa, **pkw):
                if Path(path).resolve() == Path(bound.arguments["llm_path"]).resolve():
                    pkw["device_map"] = {"": 0}
                    print("[load] translator directly onto CUDA", flush=True)
                return original_from_pretrained(path, *pa, **pkw)

            AutoModelForCausalLM.from_pretrained = classmethod(direct_load)
            try:
                original_init(*bound.args, **bound.kwargs)
            finally:
                if original_descriptor is None:
                    del AutoModelForCausalLM.from_pretrained
                else:
                    AutoModelForCausalLM.from_pretrained = original_descriptor

        Qwen35AudioForCausalLM.__init__ = volta_init
        torch.backends.cuda.enable_flash_sdp(False)
        torch.backends.cuda.enable_mem_efficient_sdp(False)
        torch.backends.cuda.enable_math_sdp(True)
        # Torch 2.6's private empty-state planner fails to select exact
        # keys when the checkpoint has no planner_data. Allocate only the
        # named tensors and use the public flat-state loader instead.
        from torch.distributed.checkpoint import DefaultLoadPlanner, load_state_dict
        from torch.distributed.checkpoint.metadata import TensorStorageMetadata
        from torch.distributed.checkpoint import state_dict_loader
        original_load = state_dict_loader._load_state_dict_from_keys

        def load_flat_keys(keys=None, *, storage_reader=None, **kwargs):
            if storage_reader is None or not isinstance(keys, set) or not keys:
                return original_load(keys, storage_reader=storage_reader, **kwargs)
            metadata = storage_reader.read_metadata()
            if metadata.planner_data:
                return original_load(keys, storage_reader=storage_reader, **kwargs)
            state = {}
            for key in sorted(keys):
                meta = metadata.state_dict_metadata[key]
                if not isinstance(meta, TensorStorageMetadata):
                    raise RuntimeError(f"unexpected non-tensor checkpoint key: {key}")
                state[key] = torch.empty(meta.size, dtype=meta.properties.dtype, device="cpu")
            load_state_dict(state, storage_reader=storage_reader, no_dist=True,
                            planner=DefaultLoadPlanner(flatten_state_dict=False,
                                                       allow_partial_load=True))
            if set(state) != keys:
                raise RuntimeError("checkpoint key selection failed")
            return state

        state_dict_loader._load_state_dict_from_keys = load_flat_keys
    print(f"Index-Echo GPU {torch.cuda.get_device_name(0)}; ST dtype={dtype}; torch={torch.__version__}", flush=True)

    # Adapt the current export to the older official HTTP contract without
    # touching model weights. Request-local seed is consumed inside the
    # upstream serialized model call, not by an unsynchronized RNG mutation.
    import contextvars
    from modeling_dubbing import DubbingBridgeModel
    request_seed = contextvars.ContextVar("echo_seed", default=42)
    original_load = DubbingBridgeModel.from_pretrained

    def load_compatible(cls, *a, **kw):
        loaded = original_load(*a, **kw)
        pipe = loaded._pipe
        original_extract, original_synth = pipe.extract, pipe.synth

        def extract(*a, **kw):
            result = original_extract(*a, **kw)
            result["zh"] = result.get("src_line") or result.get("zh", "")
            return result

        def synth(*a, **kw):
            kw.setdefault("seed", request_seed.get())
            wav, info = original_synth(*a, **kw)
            info["zh"] = info.get("src_line") or info.get("zh", "")
            return wav, info

        pipe.extract = extract
        pipe.synth = synth
        return loaded

    DubbingBridgeModel.from_pretrained = classmethod(load_compatible)
    from serve_s2st import build_app
    app = build_app(str(model))
    cold_start_seconds = time.monotonic() - started
    metrics = {"successful_requests": 0, "failed_requests": 0, "last_request_seconds": None}
    # Include exact model/runtime identity in the service's health response.
    # Keep all other upstream endpoints unchanged.
    from fastapi import Request

    @app.middleware("http")
    async def health_identity(request: Request, call_next):
        if request.url.path == "/healthz" and request.method == "GET":
            from fastapi.responses import JSONResponse
            return JSONResponse({"ok": True, "langs": ["en", "es", "ja", "ko", "zh"],
                                 "model_revision": args.revision,
                                 "quality_protocol": 2,
                                 "translator_dtype": str(dtype),
                                 "gpu": torch.cuda.get_device_name(0),
                                 "allocated_bytes": torch.cuda.memory_allocated(0),
                                 "reserved_bytes": torch.cuda.memory_reserved(0),
                                 "peak_allocated_bytes": torch.cuda.max_memory_allocated(0),
                                 "cold_start_seconds": round(cold_start_seconds, 3),
                                 **metrics})
        if request.url.path not in ("/s2st", "/s2tt") or request.method != "POST":
            return await call_next(request)
        from fastapi.responses import JSONResponse
        try:
            seed = int(request.headers.get("x-videoroll-echo-seed", "42"))
            if not 0 <= seed <= 2147483647:
                raise ValueError("seed out of range")
        except ValueError:
            return JSONResponse({"ok": False, "error": "invalid seed"}, status_code=400)
        token = request_seed.set(seed)
        begin = time.monotonic()
        try:
            response = await call_next(request)
        except Exception:
            metrics["failed_requests"] += 1
            raise
        finally:
            request_seed.reset(token)
        if response.status_code < 400:
            metrics["successful_requests"] += 1
            metrics["last_request_seconds"] = round(time.monotonic() - begin, 3)
        else:
            metrics["failed_requests"] += 1
        return response

    import uvicorn
    uvicorn.run(app, host="127.0.0.1", port=args.port, log_level="info")


if __name__ == "__main__":
    main()
