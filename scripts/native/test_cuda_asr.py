#!/usr/bin/env python3
"""Focused no-GPU tests for the CUDA V2 adapter."""
from types import SimpleNamespace
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import numpy as np
import cuda_asr


def segment(start, end, text, score=-1.6, silence=0.7):
    return SimpleNamespace(start=start, end=end, text=text, avg_logprob=score,
                           no_speech_prob=silence, compression_ratio=1.1, words=[])


class PreflightTests(unittest.TestCase):
    def test_gpu_probe_transient_driver_errors(self):
        import subprocess
        for status in (6, 9, 15):
            with self.subTest(status=status), patch.object(cuda_asr.subprocess, "check_output", side_effect=subprocess.CalledProcessError(status, "nvidia-smi")):
                with self.assertRaises(cuda_asr.GPUNotReady):
                    cuda_asr.gpu_memory()
        with patch.object(cuda_asr.subprocess, "check_output", side_effect=subprocess.TimeoutExpired("nvidia-smi", 5)):
            with self.assertRaises(cuda_asr.GPUNotReady):
                cuda_asr.gpu_memory()
        with patch.object(cuda_asr.subprocess, "check_output", return_value="32768, 12345\n"):
            self.assertEqual(cuda_asr.gpu_memory(), (32768, 12345))
        with patch.object(cuda_asr.subprocess, "check_output", side_effect=subprocess.CalledProcessError(2, "nvidia-smi")):
            with self.assertRaises(subprocess.CalledProcessError):
                cuda_asr.gpu_memory()

    def test_gpu_not_ready_never_enters_admission(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = root / "large-v3"
            model.mkdir()
            (model / "model.bin").touch()
            (model / "config.json").touch()
            with patch.dict("os.environ", {"VIDEOROLL_CUDA_ASR_MODEL_ROOT": tmp}), \
                 patch.object(cuda_asr, "_load_audio", return_value=np.ones(16000)), \
                 patch.object(cuda_asr, "_speech_clips", return_value=([{"start": 0.0, "end": 1.0}], 1.0)), \
                 patch.object(cuda_asr, "gpu_memory", side_effect=cuda_asr.GPUNotReady("driver not ready")), \
                 patch.object(cuda_asr, "gpu_admission", side_effect=AssertionError("GPU not ready")):
                with self.assertRaises(cuda_asr.GPUNotReady):
                    cuda_asr.transcribe({"kind":"asr","engine":"cuda-whisper",
                                          "model_path":str(model),"audio":"unused.wav"})

    def test_silent_audio_never_acquires_gpu_or_loads_model(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = root / "large-v3"
            model.mkdir()
            (model / "model.bin").touch()
            (model / "config.json").touch()
            with patch.dict("os.environ", {"VIDEOROLL_CUDA_ASR_MODEL_ROOT": tmp}), \
                 patch.object(cuda_asr, "_load_audio", return_value=np.zeros(16000)), \
                 patch.object(cuda_asr, "_speech_clips", return_value=([], 0.0)), \
                 patch.object(cuda_asr, "gpu_admission", side_effect=AssertionError("GPU not needed")):
                result = cuda_asr.transcribe({"kind":"asr","engine":"cuda-whisper",
                                              "model_path":str(model),"audio":"unused.wav"})
        self.assertEqual(result["gpu_admission"], "no_speech")
        self.assertEqual(result["diagnostics"]["gpu_wait_ms"], 0)
        self.assertEqual(result["diagnostics"]["model_load_ms"], 0)
        self.assertEqual(result["diagnostics"]["inference_ms"], 0)
        self.assertEqual(result["segments"], [])


class BatchedAdapterTests(unittest.TestCase):
    def test_batched_call_keeps_timestamps_and_explicit_chunk_length(self):
        observed = {}
        class FakePipeline:
            def transcribe(self, samples, **kwargs):
                observed.update(kwargs)
                return iter(()), SimpleNamespace(language="zh")
        with patch.object(cuda_asr, "_BATCHED_MODEL", FakePipeline()):
            segments, info = cuda_asr._run_batched(
                samples=[], clips=[{"start": 1.0, "end": 2.0}], language="zh",
                batch_size=4, beam_size=1, initial_prompt="topic", hotwords="term",
                language_detection_threshold=0.5, language_detection_segments=3,
                chunk_length=30, multilingual=True, repetition_penalty=1.1, no_repeat_ngram_size=4,
            )
        self.assertEqual(segments, [])
        self.assertEqual(info.language, "zh")
        self.assertEqual(observed["batch_size"], 4)
        self.assertEqual(observed["chunk_length"], 30)
        self.assertTrue(observed["word_timestamps"])
        self.assertFalse(observed["without_timestamps"])
        self.assertFalse(observed["condition_on_previous_text"])
        self.assertEqual(observed["clip_timestamps"], [{"start": 1.0, "end": 2.0}])
        self.assertEqual(observed["hotwords"], "term")
        self.assertEqual(observed["initial_prompt"], "topic")
        self.assertNotIn("hallucination_silence_threshold", observed)
        self.assertIsNone(observed["max_new_tokens"])
        self.assertTrue(observed["multilingual"])
        self.assertEqual(observed["repetition_penalty"], 1.1)
        self.assertEqual(observed["no_repeat_ngram_size"], 4)

    def test_native_retry_preserves_neighbors_and_long_clip(self):
        old = [segment(0, 1, "trusted", -0.2, 0.1),
               segment(2, 20, "first uncertain"),
               segment(20, 37, "second uncertain"),
               segment(38, 40, "trusted tail", -0.2, 0.1)]
        new = [segment(2, 20, "first corrected", -0.2, 0.1),
               segment(20, 37, "second corrected", -0.2, 0.1)]
        model = SimpleNamespace(transcribe=unittest.mock.Mock(return_value=(iter(new), None)))
        with patch.object(cuda_asr, "_MODEL", model):
            out, regions, count = cuda_asr._retry_low_confidence(np.zeros(40 * 16000), old, "zh", 4, {"hallucination_silence_threshold": 1.7})
        kwargs = model.transcribe.call_args.kwargs
        self.assertEqual(kwargs["clip_timestamps"], [2, 37])
        self.assertEqual(kwargs["temperature"], [0.0, 0.2, 0.4, 0.6])
        self.assertEqual(kwargs["hallucination_silence_threshold"], 1.7)
        self.assertEqual(out, [old[0], *new, old[3]])
        self.assertEqual((regions, count), (1, 2))

    def test_retry_rejects_partial_transcript(self):
        old = [segment(2, 20, "first uncertain"), segment(20, 37, "second uncertain")]
        new = [segment(2, 20, "first corrected", -0.2, 0.1)]
        model = SimpleNamespace(transcribe=unittest.mock.Mock(return_value=(iter(new), None)))
        with patch.object(cuda_asr, "_MODEL", model):
            out, _, _ = cuda_asr._retry_low_confidence(np.zeros(40 * 16000), old, "zh", 4, {})
        self.assertEqual(out, old)

    def test_retry_rejects_overlap_with_trusted_neighbor(self):
        old = [segment(2, 5, "uncertain"), segment(5, 7, "trusted", -0.2, 0.1)]
        new = [segment(2, 5.1, "incorrect overlap", -0.1, 0.1)]
        model = SimpleNamespace(transcribe=unittest.mock.Mock(return_value=(iter(new), None)))
        with patch.object(cuda_asr, "_MODEL", model):
            out, _, _ = cuda_asr._retry_low_confidence(np.zeros(10 * 16000), old, "zh", 4, {})
        self.assertEqual(out, old)


class RuntimeStatusTests(unittest.TestCase):
    def test_unloaded_model_status_never_reads_device_property(self):
        class Unloaded:
            model_is_loaded = False
            @property
            def device(self):
                raise RuntimeError("model is unloaded")
        with patch.object(cuda_asr, "_MODEL", SimpleNamespace(model=Unloaded())), \
             patch.object(cuda_asr, "_KEY", ("/models/large-v3", 0, "float16")):
            result = cuda_asr.runtime_status()
        self.assertTrue(result["resident"])
        self.assertFalse(result["loaded"])
        self.assertEqual(result["active_batches"], 0)


class EncodedRetryTests(unittest.TestCase):
    def test_reuses_encoder_and_preserves_trusted_rows(self):
        from unittest.mock import Mock
        encoder = object()
        tokenizer = SimpleNamespace(decode=lambda tokens: "word " * len(tokens),
                                    encode=lambda prompt: [])
        options = SimpleNamespace(initial_prompt=None, without_timestamps=False, hotwords=None,
                                  multilingual=False, max_new_tokens=None, patience=1.0,
                                  length_penalty=1.0, suppress_blank=True, suppress_tokens=[],
                                  repetition_penalty=1.0, no_repeat_ngram_size=0)
        original = [{"tokens":[1,2,3], "avg_logprob":-1.8, "no_speech_prob":0.7},
                    {"tokens":[4,5,6], "avg_logprob":-0.1, "no_speech_prob":0.1}]
        candidates = [SimpleNamespace(sequences_ids=[[7,8,9]], scores=[-0.3], no_speech_prob=0.1),
                      SimpleNamespace(sequences_ids=[[10,11,12]], scores=[-0.1], no_speech_prob=0.1)]
        generate = Mock(return_value=candidates)
        model = SimpleNamespace(model=SimpleNamespace(generate=generate),
                                get_prompt=Mock(return_value=[100,101,102]), max_length=448)
        pipeline = SimpleNamespace(model=model, encoder_retry_beam=3,
                                   encoder_retry_stats={"batches":0,"candidates":0,"replacements":0,"elapsed_ms":0})
        result = cuda_asr._retry_encoded_batch(pipeline, encoder, original, tokenizer, options)
        self.assertIs(generate.call_args.args[0], encoder)
        self.assertEqual(generate.call_args.kwargs["beam_size"], 3)
        self.assertEqual(result[0]["tokens"], [7,8,9])
        self.assertIs(result[1], original[1])
        self.assertEqual(pipeline.encoder_retry_stats["replacements"], 1)


class BatchJournalTests(unittest.TestCase):
    def test_reopens_and_checks_fingerprint(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "audio.wav.cuda-batches.json"
            first = cuda_asr.BatchJournal(path, "identity-a")
            first.put("a", [[{"text": "test"}]], np.float64(1.25))
            second = cuda_asr.BatchJournal(path, "identity-a")
            self.assertEqual(second.get("a")["last_speech_timestamp"], 1.25)
            self.assertEqual(second.hits, 1)
            self.assertIsNone(cuda_asr.BatchJournal(path, "identity-b").get("a"))
            path.write_text("{broken")
            self.assertIsNone(cuda_asr.BatchJournal(path, "identity-a").get("a"))

    def test_cached_batch_replays_alignment_state(self):
        from faster_whisper import BatchedInferencePipeline
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "journal.json"
            pipeline = cuda_asr._make_batched_pipeline(object())
            tokenizer = SimpleNamespace(language=1, task=2)
            options = SimpleNamespace(word_timestamps=True)
            features = np.zeros((2, 128, 3000), dtype=np.float32)
            meta = [{"offset": 0.0, "duration": 1.0}]
            def forward(instance, *args):
                instance.last_speech_timestamp = np.float64(1.0)
                return [[{"text": "ok"}]]
            pipeline.journal = cuda_asr.BatchJournal(path, "id")
            with patch.object(BatchedInferencePipeline, "forward", autospec=True, side_effect=forward) as base:
                expected = pipeline.forward(features, tokenizer, meta, options)
                self.assertEqual(base.call_count, 1)
                pipeline.last_speech_timestamp = 0.0
                pipeline.journal = cuda_asr.BatchJournal(path, "id")
                self.assertEqual(pipeline.forward(features, tokenizer, meta, options), expected)
                self.assertEqual(pipeline.last_speech_timestamp, 1.0)
                self.assertEqual(base.call_count, 1)


if __name__ == "__main__":
    unittest.main()
