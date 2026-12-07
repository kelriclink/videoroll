"""Streaming alignment and validated cache regressions without external services."""
import json
import os
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest.mock import patch

import numpy as np
import soundfile as sf
from backend.app.adapters import audio
from backend.app.audio_mode import is_original_audio


def reference(segments, paths, cache):
    """Small sequential reference for the bounded-gap alignment policy."""
    import copy
    rows=copy.deepcopy(segments)
    sample_rate=audio._audio_duration(paths[0])[1]
    durations=[audio._audio_duration(path)[0] for path in paths]
    base=audio._base_speed_factor(rows,paths)
    final=np.zeros(0,dtype=np.float32)
    for index,(s,p) in enumerate(zip(rows,paths)):
        cursor=len(final)
        scheduled=max(0,int(round(float(s["start_time"])*sample_rate/1000)))
        start_frame=max(cursor,scheduled)
        start=start_frame*1000/sample_rate
        if scheduled>cursor:
            final=np.concatenate([final,audio._silence((scheduled-cursor)/sample_rate,sample_rate)])
        target_end=audio._alignment_target_end_ms(rows,index,durations[index],base,start)
        desired=max(0.0,(target_end-start)/1000)
        if is_original_audio(s):
            y,r=audio._load_audio(p)
            y=audio._resample(y,r,sample_rate)[:max(0,int(round(durations[index]*sample_rate)))]
        else:
            ratio=base*audio._local_factor(durations[index],base,desired)
            y,r=audio._stretch_segment(p,ratio,desired,cache)
            y=audio._resample(y,r,sample_rate)[:max(0,int(round(desired*sample_rate)))]
        end=start+len(y)/sample_rate*1000
        final=np.concatenate([final,y])
        s["actual_start_time"]=int(round(start));s["actual_end_time"]=int(round(end))
    return final,rows,sample_rate


class AlignmentTests(unittest.TestCase):
    def test_equivalence_concurrency_cache_invalidation(self):
        with tempfile.TemporaryDirectory() as tmp,patch.dict(os.environ,{"VIDEOROLL_ALIGNMENT_WORKERS":"4"}):
            root=Path(tmp);session=root/"session";tts=session/"segments/tts";tts.mkdir(parents=True)
            segments=[];paths=[]
            for i in range(12):
                sr=8000
                x=np.sin(np.arange(4000+(i%3)*500)*.03).astype(np.float32)*.25
                p=tts/f"{i+1:04d}.wav";sf.write(p,x,sr);paths.append(p)
                start=i*700 if i<6 else 6000+(i-6)*1000
                segments.append({"start_time":start,"end_time":start+500,"dst":"test","audio_mode":"original" if i==2 else "tts"})
            translation=root/"translation.json";translation.write_text(json.dumps({"translation":segments}))
            lock=threading.Lock();calls=[];live=0;peak=0
            def load(p):
                return sf.read(p,dtype="float32")
            def stretch(p,ratio,target,cache):
                nonlocal live,peak
                with lock:
                    calls.append(p.name);live+=1;peak=max(peak,live)
                try:
                    time.sleep(.01)
                    y,r=load(p)
                    n=min(int(len(y)*ratio),int(target*r))
                    return np.interp(np.linspace(0,len(y)-1,n),np.arange(len(y)),y).astype(np.float32),r
                finally:
                    with lock:live-=1
            with patch.object(audio,"_load_audio",load),patch.object(audio,"_stretch_segment",stretch):
                expected,rows,sr=reference(segments,paths,root)
                ref=root/"expected.wav";sf.write(ref,expected,sr)
                calls.clear();peak=0
                seen=[]
                out,timing=audio.merge_tts_audio(translation,tts,session,lambda p,m:seen.append(p))
                self.assertEqual(sf.read(out,dtype="int16")[0].tobytes(),sf.read(ref,dtype="int16")[0].tobytes())
                self.assertEqual(json.loads(timing.read_text())["translation"],rows)
                self.assertGreater(peak,1)
                self.assertEqual(seen[-1],100)
                calls.clear()
                out.unlink();timing.unlink()
                audio.merge_tts_audio(translation,tts,session)
                self.assertEqual(calls,[])
                cache=session/"segments/stretched/.alignment-v2"
                for p in cache.glob("0001-*.wav"):p.write_bytes(b"bad")
                audio.merge_tts_audio(translation,tts,session)
                self.assertTrue(calls);self.assertEqual(set(calls),{"0001.wav"})
                calls.clear()
                sf.write(paths[1],np.zeros(sf.info(paths[1]).frames,dtype=np.float32),8000)
                audio.merge_tts_audio(translation,tts,session)
                self.assertTrue(calls);self.assertEqual(set(calls),{"0002.wav"})

    def test_gap_borrowing_is_bounded_and_next_sentence_does_not_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);session=root/"session";tts=session/"segments/tts";tts.mkdir(parents=True)
            samples=np.ones(16000,dtype=np.float32)*0.1
            sf.write(tts/"0001.wav",samples,8000)
            sf.write(tts/"0002.wav",samples,8000)
            translation=root/"translation.json"
            translation.write_text(json.dumps({"translation":[
                {"start_time":0,"end_time":1000,"dst":"first","audio_mode":"tts"},
                {"start_time":1400,"end_time":2400,"dst":"second","audio_mode":"tts"},
            ]}))
            with patch.object(audio,"_stretch_segment",lambda path,ratio,target,cache:(sf.read(path,dtype="float32")[0],8000)):
                output,timing=audio.merge_tts_audio(translation,tts,session)
            rows=json.loads(timing.read_text())["translation"]
            self.assertEqual(rows[0]["actual_start_time"],0)
            self.assertEqual(rows[0]["actual_end_time"],1600)
            self.assertEqual(rows[1]["actual_start_time"],1600)
            self.assertLessEqual(rows[1]["actual_start_time"]-1400, audio.MAX_CUMULATIVE_DRIFT_MS)
            self.assertEqual(sf.info(output).frames,2600*8)

    def test_cumulative_start_drift_is_bounded_across_long_clips(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);session=root/"session";tts=session/"segments/tts";tts.mkdir(parents=True)
            samples=np.ones(16000,dtype=np.float32)*0.1
            rows=[
                {"start_time":0,"end_time":1000,"dst":"first","audio_mode":"tts"},
                {"start_time":1000,"end_time":2000,"dst":"second","audio_mode":"tts"},
                {"start_time":2000,"end_time":3000,"dst":"third","audio_mode":"tts"},
            ]
            for index in range(1,4):
                sf.write(tts/f"{index:04d}.wav",samples,8000)
            translation=root/"translation.json"
            translation.write_text(json.dumps({"translation":rows}))
            with patch.object(audio,"_stretch_segment",lambda path,ratio,target,cache:(sf.read(path,dtype="float32")[0],8000)):
                output,timing=audio.merge_tts_audio(translation,tts,session)
            aligned=json.loads(timing.read_text())["translation"]
            starts=[item["actual_start_time"] for item in aligned]
            self.assertEqual(starts,[0,1500,2500])
            self.assertLessEqual(
                max(item["actual_start_time"]-item["start_time"] for item in aligned),
                audio.MAX_CUMULATIVE_DRIFT_MS,
            )
            self.assertEqual(aligned[-1]["actual_end_time"],3500)
            self.assertEqual(sf.info(output).frames,3500*8)

    def test_interruption_preserves_completed_stretches(self):
        with tempfile.TemporaryDirectory() as tmp,patch.dict(os.environ,{"VIDEOROLL_ALIGNMENT_WORKERS":"2"}):
            root=Path(tmp);tts=root/"tts";tts.mkdir()
            rows=[]
            for i in range(8):
                sf.write(tts/f"{i+1:04d}.wav",np.ones(4000,dtype=np.float32)*.1,8000)
                rows.append({"start_time":i*1000,"end_time":i*1000+500,"dst":"test"})
            t=root/"t.json";t.write_text(json.dumps({"translation":rows}))
            calls=[]
            def stretch(p,ratio,target,cache):
                calls.append(p.name);return sf.read(p,dtype="float32")
            def interrupt(progress,message):
                if progress>=50:raise RuntimeError("injected interruption")
            with patch.object(audio,"_stretch_segment",stretch):
                with self.assertRaisesRegex(RuntimeError,"injected interruption"):
                    audio.merge_tts_audio(t,tts,root/"session",interrupt)
                self.assertFalse((root/"session/tmp/audio_dubbing.wav").exists())
                calls.clear()
                audio.merge_tts_audio(t,tts,root/"session")
                self.assertFalse(set(calls)&{"0001.wav","0002.wav","0003.wav","0004.wav"})
                self.assertTrue((root/"session/tmp/audio_dubbing.wav").exists())


if __name__=="__main__":
    unittest.main()
