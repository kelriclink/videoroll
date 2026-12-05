#!/usr/bin/env python3
"""Isolated codec-only FP32 versus CUDA FP16-autocast trial. Never changes
production precision or writes experimental tokens to the reference cache."""
import argparse
from contextlib import ExitStack
import fcntl
import json
from pathlib import Path
import subprocess
import time
import types

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--runtime",type=Path,required=True)
    parser.add_argument("--fixtures",type=Path,required=True)
    args=parser.parse_args()
    root=args.runtime.resolve()
    if not (root/"videoroll-control.json").is_file():
        raise SystemExit("Supply the actual production runtime for GPU fencing")
    # Refuse rather than compete with any running pipeline or allocation.
    with ExitStack() as stack:
        for name in (".videoroll-native-gpu.lock",
                     ".videoroll-moss-demucs-memory-v1.lock"):
            f=stack.enter_context((root/name).open("a"))
            try:
                fcntl.flock(f,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except BlockingIOError:
                print(json.dumps({"status":"blocked","reason":"production GPU lease held","lock":name}))
                return 75
        free=int(subprocess.check_output(["nvidia-smi","--query-gpu=memory.free","--format=csv,noheader,nounits"],text=True).splitlines()[0])
        mem={k:int(v.split()[0]) for k,v in (l.split(":",1) for l in Path("/proc/meminfo").read_text().splitlines()) if v.strip() and v.split()[0].isdigit()}
        if free<24000 or mem.get("MemAvailable",0)<14*1024**2 or (mem.get("SwapTotal",0)>0 and mem.get("SwapFree",0)<1024**2):
            print(json.dumps({"status":"blocked","reason":"insufficient idle resource headroom","gpu_free_mib":free,"ram_available_mib":mem.get("MemAvailable",0)//1024,"swap_free_mib":mem.get("SwapFree",0)//1024}))
            return 75
        import torch
        import moss_tts_batch as moss
        from gpu_cooperative import torch_exclusive_dubbing_unit
        paths=sorted(args.fixtures.glob("ref8-*.wav"))
        if len(paths)<3:
            raise ValueError("Need at least three reference WAV files")
        paths=[str(p) for p in paths[:8]]
        with torch_exclusive_dubbing_unit(root):
            processor=moss._ensure_processor()
            moss._move_codec("cuda")
            codec=processor.audio_tokenizer
            quantizer=codec.quantizer
            original_forward=quantizer.forward
            original_decode=quantizer.decode_codes
            def forward(self,x,*a,**kw):
                with torch.autocast("cuda",enabled=False):
                    return original_forward(x.float(),*a,**kw)
            def decode_codes(self,*a,**kw):
                with torch.autocast("cuda",enabled=False):
                    return original_decode(*a,**kw)
            quantizer.forward=types.MethodType(forward,quantizer)
            quantizer.decode_codes=types.MethodType(decode_codes,quantizer)
            def measure(mixed,fn):
                torch.cuda.empty_cache()
                torch.cuda.reset_peak_memory_stats()
                torch.cuda.synchronize()
                start=time.monotonic()
                with torch.inference_mode(),torch.autocast("cuda",enabled=mixed,dtype=torch.float16,cache_enabled=False):
                    out=fn()
                torch.cuda.synchronize()
                return out,round(time.monotonic()-start,4),round(torch.cuda.max_memory_allocated()/2**20)
            try:
                baseline,_,_=measure(False,lambda:processor.encode_audios_from_path(paths))
                # The upstream streaming decoder hardcodes chunk_duration=8 and
                # rejects batch_size>1. Compare identical individual sequences.
                def decode_all():
                    return [processor.decode_audio_codes([codes])[0] for codes in baseline]
                for repeat,order in enumerate(((False,True),(True,False)),1):
                    for mixed in order:
                        codes,enc,enc_peak=measure(mixed,lambda:processor.encode_audios_from_path(paths))
                        wav,dec,dec_peak=measure(mixed,decode_all)
                        base_wav,_,_=measure(False,decode_all)
                        assert len(codes)==len(wav)==len(baseline)
                        assert all(x.shape==y.shape for x,y in zip(codes,baseline))
                        agreement=sum(int((x==y).sum()) for x,y in zip(codes,baseline))/sum(x.numel() for x in baseline)
                        errors=[]
                        for x,y in zip(wav,base_wav):
                            assert x.shape==y.shape and torch.isfinite(x).all() and x.abs().max()>1e-5
                            errors.append(float(10*torch.log10((y.square().mean()+1e-12)/((x-y).square().mean()+1e-12))))
                        print(json.dumps({"status":"sample","mode":"fp16_autocast" if mixed else "fp32","repeat":repeat,"refs":len(paths),"encode_s":enc,"decode_s":dec,"encode_peak_mib":enc_peak,"decode_peak_mib":dec_peak,"token_agreement":agreement,"decoder_min_snr_db":min(errors)}),flush=True)
            finally:
                quantizer.forward=original_forward
                quantizer.decode_codes=original_decode
                moss.release_moss()
    return 0
if __name__=="__main__":
    raise SystemExit(main())
