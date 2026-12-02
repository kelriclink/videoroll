"""Bounded deterministic ensemble scheduling for qualified HTDemucs models.

Evaluate independent submodels in bounded groups, keeping the original
shift draws, split weighting and final accumulation order. Each CUDA thread
uses an independent stream. Whole-track outputs remain on the CPU.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
import random
import threading

class UnsupportedEnsemble(ValueError):
    pass

def parallel_ensemble(model,mix,*,device="cuda",shifts=3,seed=41,workers=2,
                      overlap=.25,segment=None,compute_gate=None,rng_state=None,callback=None,callback_arg=None):
    import torch
    from demucs.apply import BagOfModels,apply_model
    if not isinstance(model,BagOfModels) or mix.device.type!="cpu":
        raise UnsupportedEnsemble("ensemble benchmark requires a model bag and CPU mixture")
    if not 1<=workers<=2 or not 1<=shifts<=5:
        raise UnsupportedEnsemble("experiment supports at most two concurrent models")
    device=torch.device(device)
    rng=random.Random(seed)
    if rng_state is not None:rng.setstate(rng_state)
    offsets=[]
    leaf_counts=[]
    for m in model.models:
        # HTDemucs sinusoidal positional embeddings consume a Python RNG
        # draw on every forward even when sin_random_shift is zero.
        # Reproduce the sequential draw order before starting threads.
        # Nonzero random position shifts and random sparse attention are
        # not yet supported by this experimental planner.
        transformer=getattr(m,"crosstransformer",None)
        embedding=getattr(transformer,"emb",None)
        if embedding=="sin" and transformer.sin_random_shift!=0:
            raise UnsupportedEnsemble("random positional shifts are unsupported")
        if any(getattr(layer,"auto_sparsity",False) or getattr(layer,"sparse",False) for layer in m.modules()):
            raise UnsupportedEnsemble("sparse attention is unsupported")
        max_shift=int(.5*m.samplerate)
        segment_length=int(m.samplerate*(segment if segment is not None else m.segment))
        stride=int((1-overlap)*segment_length)
        if stride<=0:raise UnsupportedEnsemble("invalid segment stride")
        plan=[]
        leaves=0
        for _ in range(shifts):
            offset=rng.randint(0,max_shift)
            plan.append(offset)
            count=len(range(0,mix.shape[-1]+max_shift-offset,stride))
            leaves+=count
            if embedding=="sin":
                for _ in range(count):rng.randrange(1)
        offsets.append(plan)
        leaf_counts.append(leaves)
    gate=compute_gate or nullcontext
    progress_lock=threading.Lock()
    finished=0
    def report(info):
        nonlocal finished
        if callback is None or info.get("state")!="end":return
        with progress_lock:
            finished+=1
            # Adapter consumes the original callback schema. Represent
            # aggregate completed forwards as one synthetic model.
            value=min(shifts-1e-9,finished/sum(leaf_counts)*shifts)
            extra=dict(callback_arg or {})
            extra.update(models=1,model_idx_in_bag=0,shift_idx=int(value),
                         audio_length=mix.shape[-1],
                         segment_offset=int((value-int(value))*mix.shape[-1]),
                         state="end")
            callback(extra)
    def infer(index):
        m=model.models[index]
        old_device=next(m.parameters()).device
        stream=torch.cuda.Stream(device=device) if device.type=="cuda" else None
        with (torch.cuda.stream(stream) if stream is not None else nullcontext()),torch.inference_mode():
            try:
                with gate():m.to(device)
                out=apply_model(m,mix,shifts=shifts,split=True,overlap=overlap,
                                segment=segment,device=device,compute_gate=compute_gate,
                                shift_offsets=offsets[index],callback=report if callback else None)
                if stream is not None:stream.synchronize()
                return out.cpu()
            finally:
                with gate():
                    if stream is not None:stream.synchronize()
                    m.to(old_device)
                    if stream is not None:stream.synchronize()
    total=0.
    totals=[0.]*len(model.sources)
    with torch.inference_mode(),ThreadPoolExecutor(max_workers=workers) as pool:
        for start in range(0,len(model.models),workers):
            # No unbounded future collection on long input.
            jobs=[pool.submit(infer,i) for i in range(start,min(start+workers,len(model.models)))]
            for j,job in enumerate(jobs,start):
                out=job.result()
                for k,w in enumerate(model.weights[j]):
                    out[:,k,:,:]*=w;totals[k]+=w
                total+=out
            del jobs,out
    with torch.inference_mode():
        for k,n in enumerate(totals):total[:,k,:,:]/=n
    if rng_state is not None:random.setstate(rng.getstate())
    return total

def qualified_ensemble(model,mix,*,device,shifts,overlap,segment,compute_gate,
                       callback=None,callback_arg=None):
    """Try the exact supported production profile, else use original serial.

    An OOM retries the same uncommitted window serially after all futures
    have joined. No CUDA error other than OOM is swallowed. The caller
    preserves the checkpoint until complete stems have been written.
    """
    import torch
    from demucs.apply import BagOfModels,apply_model
    state=random.getstate()
    profile=(isinstance(model,BagOfModels) and len(model.models)==4
             and all(type(m).__name__=="HTDemucs" for m in model.models)
             and str(device).startswith("cuda") and mix.device.type=="cpu"
             and shifts==3 and compute_gate is not None)
    if profile:
        # Leave a generous free-memory floor; the existing outer phase
        # admission still owns the real GPU budget.
        free,total=torch.cuda.mem_get_info(device)
        profile=total>=30*1024**3 and free>=8*1024**3
    if profile:
        try:
            result=parallel_ensemble(model,mix,device=device,shifts=shifts,workers=2,
                       overlap=overlap,segment=segment,compute_gate=compute_gate,
                       rng_state=state,callback=callback,callback_arg=callback_arg)
            print("VideoRoll Demucs ensemble=2",flush=True)
            return result
        except (UnsupportedEnsemble,torch.cuda.OutOfMemoryError) as e:
            print(f"VideoRoll Demucs ensemble fallback: {type(e).__name__}: {e}",flush=True)
        with compute_gate():
            torch.cuda.synchronize(device)
            torch.cuda.empty_cache()
    random.setstate(state)
    print("VideoRoll Demucs ensemble=1",flush=True)
    return apply_model(model,mix,device=device,shifts=shifts,split=True,
                       overlap=overlap,segment=segment,compute_gate=compute_gate,
                       callback=callback,callback_arg=callback_arg)
