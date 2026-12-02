"""Real FFmpeg integration, including durable mixed-audio cache recovery."""
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import numpy as np
import soundfile as sf
from backend.app.adapters import ffmpeg as adapter


class MixTests(unittest.TestCase):
    def test_real_mix_cache_and_corruption(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            rate=48000
            t=np.arange(rate*2)/rate
            voice=root/"voice.wav"
            bgm=root/"bgm.wav"
            sf.write(voice,np.sin(t*440*2*np.pi)*.2,rate)
            sf.write(bgm,np.stack([np.sin(t*220*2*np.pi)*.1]*2,axis=1),rate)
            events=[]
            out=adapter.mix_dubbing_audio(voice,bgm,root,lambda p,m:events.append(p))
            original=out.read_bytes()
            marker=out.with_suffix(".mix.json")
            self.assertTrue(marker.exists())
            self.assertEqual(events[-1],100)
            with patch.object(adapter.subprocess,"Popen",side_effect=AssertionError("cache must not encode")):
                self.assertEqual(adapter.mix_dubbing_audio(voice,bgm,root),out)
            out.write_bytes(b"damaged")
            adapter.mix_dubbing_audio(voice,bgm,root)
            self.assertEqual(original,out.read_bytes())
            old_identity=json.loads(marker.read_text())["identity"]
            sf.write(voice,np.sin(t*660*2*np.pi)*.2,rate)
            adapter.mix_dubbing_audio(voice,bgm,root)
            self.assertNotEqual(old_identity,json.loads(marker.read_text())["identity"])
            self.assertNotEqual(original,out.read_bytes())


if __name__=="__main__":
    unittest.main()
