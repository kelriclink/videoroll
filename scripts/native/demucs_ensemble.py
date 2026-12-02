"""Experimental deterministic ensemble scheduling, not used by production.

Evaluate independent submodels in bounded groups, keeping the original
shift draws, split weighting and final accumulation order. Each CUDA thread
uses an independent stream. Whole-track outputs remain on the CPU.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
import random

def parallel_ensemble(model,mix,*,device="cuda",shifts=3,seed=41,workers=2,
                      overlap=.25,segment=None,compute_gate=None):
    import torch
    from demucs.apply import BagOfModels,apply_model
    if not isinstance(model,BagOfModels) or mix.device.type!="cpu":
        raise ValueError("ensemble benchmark requires a model bag and CPU mixture")
    if not 1<=workers<=2 or not 1<=shifts<=5:
        raise ValueError("experiment supports at most two concurrent models")
    device=torch.device(device)
    rng=random.Random(seed)
    offsets=[]
    for m in model.models:
        # HTDemucs sinusoidal positional embeddings consume a Python RNG
        # draw on every forward even when sin_random_shift is zero.
        # Reproduce the sequential draw order before starting threads.
        # Nonzero random position shifts and random sparse attention are
        # not yet supported by this experimental planner.
        transformer=getattr(m,"crosstransformer",None)
        embedding=getattr(transformer,"emb",None)
        if embedding=="sin" and transformer.sin_random_shift!=0:
            raise ValueError("random positional shifts are unsupported")
        if any(getattr(layer,"auto_sparsity",False) or getattr(layer,"sparse",False) for layer in m.modules()):
            raise ValueError("sparse attention is unsupported")
        max_shift=int(.5*m.samplerate)
        segment_length=int(m.samplerate*(segment if segment is not None else m.segment))
        stride=int((1-overlap)*segment_length)
        if stride<=0:raise ValueError("invalid segment stride")
        plan=[]
        for _ in range(shifts):
            offset=rng.randint(0,max_shift)
            plan.append(offset)
            if embedding=="sin":
                for _ in range(0,mix.shape[-1]+max_shift-offset,stride):
                    rng.randrange(1)
        offsets.append(plan)
    gate=compute_gate or nullcontext
    def infer(index):
        m=model.models[index]
        old_device=next(m.parameters()).device
        stream=torch.cuda.Stream(device=device) if device.type=="cuda" else None
        try:
            with (torch.cuda.stream(stream) if stream is not None else nullcontext()),torch.inference_mode():
                with gate():m.to(device)
                out=apply_model(m,mix,shifts=shifts,split=True,overlap=overlap,
                                segment=segment,device=device,compute_gate=compute_gate,
                                shift_offsets=offsets[index])
                if stream is not None:stream.synchronize()
                return out.cpu()
        finally:
            with gate():m.to(old_device)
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
            del jobs
    with torch.inference_mode():
        for k,n in enumerate(totals):total[:,k,:,:]/=n
    return total
