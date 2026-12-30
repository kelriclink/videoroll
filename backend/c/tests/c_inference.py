"""Exercise the C executable with generated local speech and real runtime libraries."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()
ov = Path(os.environ.get('VIDEOROLL_V2_OPENVINO_RUNTIME', '/opt/videoroll/runtime/openvino-2026.4.1'))
vad = Path(os.environ.get('VIDEOROLL_V2_SILERO_RUNTIME', '/opt/videoroll/runtime/silero-v6-ort-1.30.0'))
env = dict(PATH='/usr/bin:/bin', VIDEOROLL_OPENVINO_RUNTIME=str(ov), VIDEOROLL_SILERO_RUNTIME=str(vad),
           LD_LIBRARY_PATH=f'{ov}/runtime/3rdparty/tbb/lib:{ov}/runtime/lib/intel64')


for option in ('ASAN_OPTIONS', 'UBSAN_OPTIONS'):
    if option in os.environ:
        env[option] = os.environ[option]


def request(*items, runtime=env, executable=binary):
    framed = bytearray()
    for item in items:
        raw = json.dumps(item).encode()
        framed += struct.pack('!I', len(raw)) + raw
    run = subprocess.run([executable, '--serve'], input=framed, env=runtime, stdout=subprocess.PIPE, timeout=40)
    output = run.stdout
    results = []
    for _ in items:
        assert len(output) >= 4, (run.returncode, output)
        size, = struct.unpack('!I', output[:4])
        row = json.loads(output[4:4 + size])
        assert row['ok'], row
        results.append(row['result'])
        output = output[4 + size:]
    assert not output and run.returncode == 0
    return results


with tempfile.TemporaryDirectory() as temp:
    def make(file, expr):
        path = str(Path(temp) / file)
        subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', expr, '-ar', '16000', '-ac', '1', path],
                       check=True, timeout=10)
        return path

    speech = 'flite=text=Testing local voice activity detection on this computer,adelay=500,apad=pad_dur=1'
    silent = make('silent.wav', 'anullsrc=r=16000:cl=mono:d=1')
    wav, flac = make('speech.wav', speech), make('speech.flac', speech)
    screen, timing, compressed, empty, unavailable = request(
        dict(kind='vad', audio=wav), dict(kind='vad', audio=wav, purpose='timing'),
        dict(kind='vad', audio=flac), dict(kind='vad', audio=silent), dict(kind='vad', audio=temp))
    assert screen['available'] and screen['spans'] and timing['spans'], (screen, timing)
    assert screen == compressed and screen != timing, (screen, compressed, timing)
    assert empty == dict(available=True, spans=[]) and unavailable == dict(available=False)
    assert request(dict(kind='asr', engine='openvino', device='CPU', audio=silent))[0]['segments'] == []
    print('PASS Silero VAD speech, timing, FLAC, silence and invalid input', screen, timing, flush=True)
    # TBB's device probe uses RTLD_DEEPBIND, incompatible with ASan.
    probe = os.environ.get('VR_TEST_DEVICE_BINARY', binary)
    devices = request(dict(kind='devices'), executable=probe)[0]['devices']
    assert devices
    print('PASS OpenVINO devices', devices)
    fixture = Path(temp) / 'metrics.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-o', fixture, Path(__file__).with_name('whisper_metrics_fixture.c')],
                   check=True, timeout=15)
    (Path(temp) / 'generation_config.json').write_text('{"model_field":4,"num_beams":1}')
    cfg = dict(kind='asr', engine='openvino', device='GPU.1', language='EN', audio=wav,
               model_path=temp, num_beams=3, max_new_tokens=87)
    first, second = request(cfg, cfg, runtime=dict(env, VIDEOROLL_OPENVINO_METRICS_BRIDGE=str(fixture),
                                                  VIDEOROLL_OPENVINO_CACHE_DIR=f'{temp}/cache/models'))
    span = screen['spans'][0]
    assert first['segments'] == second['segments'] == [dict(start=span['start_ms']/1000, end=span['end_ms']/1000,
                                                           text='Hello 世界')], first
    assert second['timing_vad'] == timing and second['diagnostics']['decoder_calls'] == 7
    print('PASS Whisper ABI fixture, generation options, model reuse, timing, filtering and diagnostics')
    for size in [0, 262145]:
        child = subprocess.run([binary, '--serve'], input=struct.pack('!I', size), env=env, timeout=5, stdout=subprocess.PIPE)
        assert child.returncode == 1 and not child.stdout
