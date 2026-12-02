"""VideoRoll reference-only VoxCPM2 microbatch adapter; upstream stays intact."""
from __future__ import annotations
import json
import math
import os
import time
import tempfile
from pathlib import Path

def options(runtime):
    try:
        d = json.loads((Path(runtime)/"videoroll-control.json").read_text())
    except (OSError, ValueError):
        d = {}
    b = d.get("tts_batch_size",32)
    return d.get("tts_auto_batch",True) is True, min(32,max(1,b)) if type(b) is int else 32

def groups(rows,size):
    # Sort by estimated output frames (token count); keep original output IDs.
    ordered=sorted(rows,key=lambda r:(r[0],r[1]))
    return [ordered[i:i+size] for i in range(0,len(ordered),size)]

def _step(lm,h,positions,mask):
    import torch
    from voxcpm.modules.minicpm4.model import apply_rotary_pos_emb
    b=h.shape[0]
    rope=lm.rope_emb(positions) if lm.rope_emb is not None else None
    for i,layer in enumerate(lm.layers):
        residual=h
        x=layer.input_layernorm(h)
        att=layer.self_attn
        q=att.q_proj(x).view(b,att.num_heads,1,att.head_dim)
        k=att.k_proj(x).view(b,att.num_key_value_heads,1,att.head_dim)
        v=att.v_proj(x).view(b,att.num_key_value_heads,1,att.head_dim)
        if rope is not None:
            q,k=apply_rotary_pos_emb(q,k,rope[0][:,None,None,:],rope[1][:,None,None,:])
        kc,vc=lm.kv_cache.get_layer_cache(i)
        ix=positions[:,None,None,None].expand(b,att.num_key_value_heads,1,att.head_dim)
        kc.scatter_(2,ix,k);vc.scatter_(2,ix,v)
        x=torch.nn.functional.scaled_dot_product_attention(q.contiguous(),kc.contiguous(),vc.contiguous(),attn_mask=mask,enable_gqa=True)
        x=att.o_proj(x.reshape(b,-1))
        scale=layer.scale_depth/math.sqrt(layer.num_hidden_layers) if layer.use_mup else 1.
        h=residual+x*scale
        h=h+layer.mlp(layer.post_attention_layernorm(h))*scale
    return lm.norm(h)

def synthesize(net,items,steps=10,cfg=2.0):
    """Reference-only padded causal prefill, per-row RoPE/cache positions and EOS.
    Returns (waveform or None, error) for each item, without cross-row retry."""
    import torch
    import numpy as np
    from einops import rearrange
    with torch.inference_mode():
        rows=[]
        for text,cache in items:
            if cache.get("mode")!="reference": raise ValueError("reference mode required")
            toks=net.text_tokenizer(text)
            tok=torch.tensor(toks+[net.audio_start_token],dtype=torch.long)
            rt,rf,tm,am=net._make_ref_prefix(cache["ref_audio_feat"],tok.device)
            rows.append((torch.cat((rt,tok)),torch.cat((rf,torch.zeros((len(tok),net.patch_size,net.audio_vae.latent_dim)))),torch.cat((tm,torch.ones(len(tok),dtype=torch.int32))),torch.cat((am,torch.zeros(len(tok),dtype=torch.int32))),len(toks)))
        b=len(rows); lengths=[len(r[0]) for r in rows];t=max(lengths)
        caps=[min(int(r[4]*6+10),4096) for r in rows]
        need=max(l+c for l,c in zip(lengths,caps))
        if need>net.config.max_length: raise ValueError("batch exceeds model context")
        # Short bounded cache, rounded up for allocator reuse. No truncation.
        capacity=min(net.config.max_length,max(256,1<<(need-1).bit_length()))
        lm_pair=(net.base_lm,net.residual_lm)
        old=[lm.kv_cache for lm in lm_pair]
        try:
            for lm in lm_pair: lm.setup_cache(b,capacity,net.device,net._dtype())
            def pad(x):
                return torch.cat((x,x.new_zeros((t-len(x),*x.shape[1:]))))
            text,feat,tm,am=[torch.stack([pad(r[i]) for r in rows]).to(net.device) for i in range(4)]
            feat=feat.to(net._dtype()); positions=torch.tensor(lengths,device=net.device,dtype=torch.long)
            idx=torch.arange(b,device=net.device)
            fe=net.enc_to_lm_proj(net.feat_encoder(feat))
            scale=net.config.lm_config.scale_emb if net.config.lm_config.use_mup else 1.
            combined=tm.unsqueeze(-1)*net.base_lm.embed_tokens(text)*scale+am.unsqueeze(-1)*fe
            enc,kv=net.base_lm(inputs_embeds=combined,is_causal=True);net.base_lm.kv_cache.fill_caches(kv);del kv
            enc=net.fsq_layer(enc)*am.unsqueeze(-1)+enc*tm.unsqueeze(-1)
            h=enc[idx,positions-1]
            res,kv=net.residual_lm(inputs_embeds=net.fusion_concat_proj(torch.cat((enc,am.unsqueeze(-1)*fe),dim=-1)),is_causal=True);net.residual_lm.kv_cache.fill_caches(kv);del kv
            rh=res[idx,positions-1];prefix=feat[idx,positions-1]
            # Output history is indexed by the original row, never by the compacted
            # GPU lane. Each completed lane is retired before the next LM/DiT call.
            history=feat.new_empty((b,max(caps),net.patch_size,net.audio_vae.latent_dim))
            active=idx
            counts=torch.zeros(b,dtype=torch.long,device=net.device)
            limits=torch.tensor(caps,device=net.device)
            slots=torch.arange(capacity,device=net.device)[None,None,None,:]
            row_steps=0
            compactions=0
            for i in range(max(caps)):
                row_steps+=active.numel()
                pred=net.feat_decoder(mu=torch.cat((net.lm_to_dit_proj(h),net.res_to_dit_proj(rh)),dim=-1),patch_size=net.patch_size,cond=prefix.transpose(1,2).contiguous(),n_timesteps=steps,cfg_value=cfg).transpose(1,2)
                history[:,i].index_copy_(0,active,pred)
                stop=(net.stop_head(net.stop_actn(net.stop_proj(h))).argmax(dim=-1)==1) if i>2 else torch.zeros_like(limits,dtype=torch.bool)
                stop=stop|((i+1)>=limits)
                # A nonzero produces the one host-visible size needed for compaction.
                keep=(~stop).nonzero(as_tuple=True)[0]
                if keep.numel()!=active.numel():
                    counts.index_copy_(0,active,torch.where(stop,i+1,0).to(counts.dtype))
                    if not keep.numel(): break
                    compactions+=1
                    for lm in lm_pair:
                        # StaticKVCache layout: [K/V, layers, batch, heads, length, dim].
                        lm.kv_cache.kv_cache=lm.kv_cache.kv_cache.index_select(2,keep)
                    active=active.index_select(0,keep)
                    positions=positions.index_select(0,keep)
                    limits=limits.index_select(0,keep)
                    pred=pred.index_select(0,keep)
                prefix=pred
                emb=net.enc_to_lm_proj(net.feat_encoder(pred.unsqueeze(1)))[:,0,:]
                pos=positions+i
                mask=slots<=pos[:,None,None,None]
                h=net.fsq_layer(_step(net.base_lm,emb,pos,mask))
                rh=_step(net.residual_lm,net.fusion_concat_proj(torch.cat((h,emb),dim=-1)),pos,mask)
            # Retired rows retain their own frame count and are decoded separately.
            fixed_steps=b*(i+1)
            print(f"VideoRoll TTS compact lanes={b} steps={i+1} row_steps={row_steps}/{fixed_steps} retired={b} compactions={compactions}",flush=True)
            out=[]
            for j,k in enumerate(counts.cpu().tolist()):
                if k<=0 or k>=rows[j][4]*6:
                    out.append((None,"badcase length"));continue
                try:
                    wav=net.audio_vae.decode(rearrange(history[j:j+1,:k],"b t p d -> b d (t p)").float()).squeeze().cpu().numpy().reshape(-1)
                    out.append((wav,None) if valid(wav) else (None,"invalid waveform"))
                except (RuntimeError,ValueError) as e:
                    out.append((None,str(e)))
            return out
        finally:
            for lm,cache in zip(lm_pair,old): lm.kv_cache=cache

def valid(wav):
    import numpy as np
    return wav is not None and len(wav)>0 and bool(np.isfinite(wav).all()) and float(np.sqrt(np.mean(wav.astype(np.float64)**2)))>0.0001

def install(runtime):
    from backend.app.adapters import voxcpm as adapter
    if getattr(adapter.generate_tts,"_videoroll_batch",False):return
    original=adapter.generate_tts
    from gpu_cooperative import torch_dubbing_unit as dubbing_unit
    def fallback(*args,**kwargs):
        # Non-batch fallback keeps a shared lease for the original call.
        # Short ASR requests fall back to overlap rather than blocking it.
        with dubbing_unit(runtime):
            return original(*args,**kwargs)
    def generate(translation_file,vocals_dir,session,progress_callback=None,*,original_vocals_file=None):
        enabled,size=options(runtime)
        if not enabled or size==1:
            return fallback(translation_file,vocals_dir,session,progress_callback,original_vocals_file=original_vocals_file)
        import torch
        import soundfile as sf
        from pydub import AudioSegment
        items=json.loads(translation_file.read_text(encoding="utf-8"))["translation"]
        output=session/"segments"/"tts";output.mkdir(parents=True,exist_ok=True)
        def path(i):return output/f"{i:04d}.wav"
        pending=[(i,item) for i,item in enumerate(items,1) if not path(i).is_file() and not adapter.is_original_audio(item)]
        if not pending:
            return fallback(translation_file,vocals_dir,session,progress_callback,original_vocals_file=original_vocals_file)
        with dubbing_unit(runtime):
            adapter._require_available_voxcpm_gpu_memory()
            model=adapter._load_model();net=model.tts_model
        if net.__class__.__name__!="VoxCPM2Model" or not str(net.device).startswith("cuda"):
            return fallback(translation_file,vocals_dir,session,progress_callback,original_vocals_file=original_vocals_file)
        min_ms=int(os.getenv("VOXCPM_MIN_REFERENCE_MS","1200"))
        fallbacks,global_fallback=adapter._fallback_references(vocals_dir,items,min_ms)
        steps=int(os.getenv("VOXCPM_INFERENCE_TIMESTEPS","10"));cfg=float(os.getenv("VOXCPM_CFG_VALUE","2.0"))
        total=len(items);completed=total-len(pending)
        for i,item in enumerate(items,1):
            if adapter.is_original_audio(item) and not path(i).is_file():
                if original_vocals_file is None:raise ValueError("original audio required")
                adapter._write_original_target_audio(path(i),item,original_vocals_file)
        rows=[]
        for i,item in pending:
            text=adapter._tts_text(item);ref=vocals_dir/f"{i:04d}.wav"
            fallback=not ref.is_file() or len(AudioSegment.from_file(ref))<min_ms
            if fallback:ref=fallbacks.get(adapter._speaker(item),global_fallback)
            rows.append((len(net.text_tokenizer(text)),i,text,ref,fallback))
        fallback_caches={}
        def save(row,wav):
            nonlocal completed
            if not valid(wav):raise RuntimeError(f"invalid synthesized clip {row[1]}")
            p=path(row[1])
            with tempfile.NamedTemporaryFile(dir=output,prefix=f".{p.name}.",suffix=".tmp",delete=False) as f:
                tmp=Path(f.name)
            try:
                sf.write(tmp,wav,net.sample_rate,format="WAV")
                os.replace(tmp,p)
            finally:
                tmp.unlink(missing_ok=True)
            completed+=1
            if progress_callback:progress_callback(round(completed/total*100),f"Prepared {completed}/{total} TTS clips (batch)")
        def single(row,cache):
            # Independent retries, including numerical/silence failures; retain the upstream length gate.
            opts=dict(adapter._PROMPT_CACHE_GENERATION_DEFAULTS)
            tries=opts.pop("retry_badcase_max_times",3)
            opts["retry_badcase"]=False
            for attempt in range(tries):
                try:
                    wav,_,feat=net.generate_with_prompt_cache(target_text=row[2],prompt_cache=cache,cfg_value=cfg,inference_timesteps=steps,**opts)
                    wav=wav.squeeze().float().cpu().numpy().reshape(-1)
                    if valid(wav) and feat.shape[0]<row[0]*opts["retry_badcase_ratio_threshold"]:
                        save(row,wav);return
                except (RuntimeError,ValueError) as e:
                    print(f"VideoRoll clip {row[1]} attempt {attempt+1}: {e}",flush=True)
                torch.cuda.empty_cache()
            raise RuntimeError(f"clip {row[1]} failed independent retries")
        def process(chunk):
            caches=[]
            for row in chunk:
                key=str(row[3])
                if row[4] and key in fallback_caches:c=fallback_caches[key]
                else:
                    c=net.build_prompt_cache(reference_wav_path=key)
                    if row[4]:fallback_caches[key]=c
                caches.append(c)
            start=time.monotonic()
            try:
                result=synthesize(net,[(r[2],c) for r,c in zip(chunk,caches)],steps,cfg)
            except (torch.cuda.OutOfMemoryError,RuntimeError,ValueError) as e:
                print(f"VideoRoll batch {len(chunk)} failed: {e}",flush=True)
                result=None
            if result is None:
                torch.cuda.empty_cache()
                if len(chunk)>1:
                    mid=len(chunk)//2;process(chunk[:mid]);process(chunk[mid:]);return
                single(chunk[0],caches[0]);return
            # Commit every successful row before retrying individual failures.
            for r,c,(wav,error) in zip(chunk,caches,result):
                if not error:save(r,wav)
            for r,c,(wav,error) in zip(chunk,caches,result):
                if error:
                    print(f"VideoRoll clip {r[1]} retry: {error}",flush=True)
                    single(r,c)
            print(f"VideoRoll TTS batch={len(chunk)} elapsed={time.monotonic()-start:.3f}s completed={completed}/{total}",flush=True)
        print(f"VideoRoll TTS batching enabled max_batch={size} pending={len(rows)}",flush=True)
        for chunk in groups(rows,size):
            # Includes prompt construction, recursive OOM splitting and
            # independent retries; no nested leases in process().
            with dubbing_unit(runtime):
                process(chunk)
        return output
    generate._videoroll_batch=True
    adapter.generate_tts=generate
