"""Fail closed before starting a local C/OpenVINO subtitle consumer."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import wave
from xml.etree import ElementTree


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def file(path, executable=False):
    mode = os.R_OK | (os.X_OK if executable else 0)
    require(path.is_absolute() and path.is_file() and path.stat().st_size and os.access(path, mode),
            f"missing, empty or inaccessible: {path}")
    return path


def probe(program, env, request):
    body = json.dumps(request).encode()
    reply = subprocess.run([program, '--serve'], env=env, input=struct.pack('!I', len(body)) + body,
                           stdout=subprocess.PIPE, timeout=40, check=True).stdout
    require(len(reply) >= 4 and int.from_bytes(reply[:4], 'big') == len(reply) - 4,
            'incompatible inference frame')
    msg = json.loads(reply[4:])
    require(msg['ok'] is True, f"{request['kind']} inference probe failed")
    return msg['result']


def main():
    root = Path(__file__).resolve().parent
    file(root / 'videoroll-c', True)
    native = file(root / 'videoroll-c-inference', True)
    program = file(Path(os.getenv('VIDEOROLL_C_INFERENCE') or native), True)
    for script in ('cuda_asr.py', 'gpu_cooperative.py'):
        file(root / 'scripts/native' / script)
    ov = Path(os.getenv('VIDEOROLL_V2_OPENVINO_RUNTIME') or '/opt/videoroll/runtime/openvino-2026.4.1')
    vad = Path(os.getenv('VIDEOROLL_V2_SILERO_RUNTIME') or '/opt/videoroll/runtime/silero-v6-ort-1.30.0')
    lib = ov / 'runtime/lib/intel64'
    env = dict(PATH='/usr/bin:/bin', VIDEOROLL_OPENVINO_RUNTIME=str(ov), VIDEOROLL_SILERO_RUNTIME=str(vad),
               LD_LIBRARY_PATH=f'{ov}/runtime/3rdparty/tbb/lib:{lib}')
    subprocess.run([sys.executable, '-I', '-c', 'import ctypes,sys; ctypes.CDLL(sys.argv[1])',
                    file(lib / 'libopenvino_genai_c.so')], env=env, check=True, timeout=15)
    model = Path(os.getenv('SUBTITLE_WHISPER_MODEL_DIR') or '/models/whisper') / os.getenv(
        'VIDEOROLL_C_PREFLIGHT_MODEL', 'whisper-large-v3-int8-ov')
    for config in ('config.json', 'generation_config.json', 'preprocessor_config.json'):
        require(isinstance(json.loads(file(model / config).read_bytes()), dict), config)
    for part in ('encoder_model', 'decoder_model', 'tokenizer', 'detokenizer'):
        base = model / ('openvino_' + part)
        graph = ElementTree.parse(file(base.with_suffix('.xml')))
        size = file(base.with_suffix('.bin')).stat().st_size
        require(graph.getroot().tag == 'net' and graph.find('layers') is not None, f'invalid {base}')
        for data in graph.iter('data'):
            if 'offset' in data.attrib and 'size' in data.attrib:
                require(int(data.get('offset')) + int(data.get('size')) <= size, f'truncated {base}')
    device = os.getenv('VIDEOROLL_C_PREFLIGHT_DEVICE', 'GPU.0')
    devices = probe(program, env, dict(kind='devices'))['devices']
    require(device in devices or (device == 'GPU.0' and 'GPU' in devices), f'{device} not in {devices}')
    node = os.getenv('VIDEOROLL_V2_ASR_RENDER_DEVICE_' + device.replace('.', '_'))
    if device == 'GPU.0':
        node = node or os.getenv('VIDEOROLL_V2_ASR_RENDER_DEVICE') or os.getenv('INTEL_GPU_RENDER_DEVICE')
    if node:
        require(Path(node).is_char_device(), f'not a device: {node}')
        os.close(os.open(node, os.O_RDWR))
    file(vad / 'silero_vad_v6.onnx')
    file(vad / 'libonnxruntime.so')
    with tempfile.TemporaryDirectory() as tmp:
        audio = str(Path(tmp) / 'silence.wav')
        with wave.open(audio, 'wb') as stream:
            stream.setparams((1, 2, 16000, 0, 'NONE', 'NONE'))
            stream.writeframes(bytes(32000))
        result = probe(program, env, dict(kind='vad', audio=audio))
        require(result == dict(available=True, spans=[]), 'Silero test failed')
    print(f'PASS C inference framing, Silero, OpenVINO {device}, {model}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, TypeError, KeyError, ElementTree.ParseError, subprocess.SubprocessError) as error:
        sys.exit(f'ASR preflight failed: {error}')
