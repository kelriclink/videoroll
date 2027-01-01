#!/usr/bin/env python3
"""Reproducible literal-path inventory; never run services or access secrets.

This is an inventory, not a C/shell parser or proof of arbitrary dataflow.
It includes routes and structural suffixes so reviewers can see exclusions.
Baseline line numbers remain stable while current locations show integration.
"""
import argparse
import collections
import csv
from pathlib import Path
import re
import subprocess


STRINGS = re.compile(r'"(?:\\.|[^"\\])*"')
DEPLOY_PATH = re.compile(r'/(?:opt|DATA|models|usr|var|tmp|run|home|root|etc|proc|dev|sys|bin|sbin|mnt|srv|workspace|4t)(?=/|[^A-Za-z0-9_-]|$)(?:/[A-Za-z0-9_@%.*+?=~!$:,<>-]*)*')
KEYS = {
    '/opt/social-auto-upload-rust': 'SAU_RUNTIME_DIR',
    '/opt/social-auto-upload/cookies': 'SAU_COOKIES_DIR',
    '/opt/videoroll/runtime/sau-check': 'SAU_LAUNCH_DIR; SAU_RUNTIME_DIR defaults to launcher root',
    '/opt/videoroll/venvs/social/bin/sau': 'SAU_EXECUTABLE (legacy isolated launcher default)',
    '/usr/bin/systemctl': 'SYSTEMCTL_PATH',
    '/usr/bin/nvidia-smi': 'NVIDIA_SMI_PATH',
    '/usr/bin/df': 'DF_PATH',
    '/usr/bin/intel_gpu_top': 'INTEL_GPU_TOP_PATH',
    '/usr/sbin/modprobe': 'MODPROBE_PATH',
    '/usr/bin/nvidia-modprobe': 'NVIDIA_MODPROBE_PATH',
    '/usr/bin/timeout': 'TIMEOUT_PATH',
    '/usr/sbin/runuser': 'RUNUSER_PATH',
    '/etc/systemd/system/': 'SYSTEMD_UNIT_DIR',
    '/usr/bin/ffprobe': 'VIDEOROLL_V2_FFPROBE',
    '/models/embeddings': 'EMBEDDING_MODEL_ROOT; saved rag_embedding_model_dir/request model_dir still override',
    '/models/whisper': 'SUBTITLE_WHISPER_MODEL_DIR',
    '/opt/videoroll/runtime/openvino-2026.4.1': 'VIDEOROLL_V2_OPENVINO_RUNTIME; child VIDEOROLL_OPENVINO_RUNTIME',
    '/opt/videoroll/runtime/silero-v6-ort-1.30.0': 'VIDEOROLL_V2_SILERO_RUNTIME; child VIDEOROLL_SILERO_RUNTIME',
    '/DATA/videoroll-cuda-asr/venv/bin/python': 'VIDEOROLL_V2_CUDA_ASR_PYTHON',
    '/DATA/youdub-runtime/venv/lib/python3.12/site-packages/nvidia': 'VIDEOROLL_V2_CUDA_LIBRARY_ROOT',
    '/DATA/youdub-runtime/venv/bin/python': 'VIDEOROLL_GPU_PROBE_PYTHON',
    '/DATA/videoroll-rust-youdub': 'ASR_GPU_LOCK_ROOT; VIDEOROLL_V2_YOUDUB_RUNTIME takes precedence',
    '/DATA/youdub-runtime': 'VIDEOROLL_V2_YOUDUB_RUNTIME / VIDEOROLL_YOUDUB_RUNTIME',
    '/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5': 'MOSS_TTS_MODEL_DIR',
    '/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer': 'MOSS_TTS_CODEC_DIR',
    '/tmp/videoroll': 'VIDEOROLL_V2_WORK_DIR / WORK_DIR',
    '/tmp': 'VIDEOROLL_TEMP_DIR -> TMPDIR; default temporary filesystem root',
    '/tmp/videoroll-tts-XXXXXX': 'VIDEOROLL_TEMP_DIR -> TMPDIR -> /tmp; mkstemp leaf retained',
    '/tmp/vr-captions-XXXXXX': 'VIDEOROLL_TEMP_DIR -> TMPDIR -> /tmp; mkdtemp leaf retained',
    '/run/videoroll-gpu-memory': 'GPU_MEMORY_SAMPLE_DIR',
    '/run/videoroll-gpu-memory/%s': 'GPU_MEMORY_SAMPLE_DIR',
    '/run/videoroll-gpu-readiness.json': 'GPU_READINESS_PATH',
    '/run/.videoroll-gpu-readiness.XXXXXX': 'GPU_READINESS_PATH + unique mktemp suffix',
    '/opt/videoroll-rust/current': 'VIDEOROLL_RELEASE_ROOT',
    '/opt/videoroll-rust/current/bin/videoroll-v2': 'VIDEOROLL_RELEASE_ROOT + /bin/videoroll-v2',
    '/4t/ai-models/Index-Echo-S2ST-2B': 'INDEX_ECHO_2B_MODEL_DIR',
    '/4t/ai-models/Index-Echo-S2ST-9B': 'INDEX_ECHO_9B_MODEL_DIR',
}
TOOLS = {
    'ffmpeg': 'VIDEOROLL_V2_FFMPEG / function config argument; argv[0] identity is not executable lookup',
    'ffprobe': 'VIDEOROLL_V2_FFPROBE / pinned executable fd; argv[0] identity retained',
    'yt-dlp': 'VIDEOROLL_V2_YT_DLP / download_binary; PATH fallback retained',
    'nvidia-smi': 'NVIDIA_SMI_PATH; synthetic fixture child basename retained',
    'df': 'DF_PATH; synthetic fixture child basename retained',
    'intel_gpu_top': 'INTEL_GPU_TOP_PATH; synthetic fixture child basename retained',
    'videoroll-index-echo.service': 'INDEX_ECHO_SERVICE_UNIT',
    'videoroll-rust-worker.service': 'WORKER_SERVICE_UNIT',
    'videoroll-rust@worker.service': 'WORKER_ALTERNATE_SERVICE_UNIT',
}
ROUTES = set('api accounts auth auto bilibili b youtube desktop fetch health healthz jobs login-sessions maintenance operations playout publish ready remote render-management render-workers sau settings social-login subtitle system tasks videos ws x v1 v2'.split())


def git(root, *args):
    return subprocess.check_output(['git', '-C', str(root), *args], text=True)


def selected(name):
    return (name.startswith(('backend/c/src/', 'backend/c/deploy/', 'deploy/', 'config/'))
            or Path(name).name in ('.env.example', 'videoroll.env.example'))


def literals(name, text):
    for line_number, line in enumerate(text.splitlines(), 1):
        seen = set()
        if name.startswith('backend/c/src/'):
            for match in STRINGS.finditer(line):
                token = match[0][1:-1].replace(r'\"', '"')
                candidates = []
                if token.startswith('/'):
                    candidates.append(token)
                elif token.startswith(('PATH=/', 'HOME=/')):
                    candidates.extend(token.split('=', 1)[1].split(':'))
                elif token in TOOLS:
                    candidates.append(token)
                else:
                    candidates.extend(re.findall(r':"(/[^"\\]*)', token))
                for value in candidates:
                    if value not in seen:
                        seen.add(value)
                        yield line_number, value, line.strip()
        else:
            for match in DEPLOY_PATH.finditer(line):
                value = match[0]
                if value not in seen:
                    seen.add(value)
                    yield line_number, value, line.strip()


def owner(name):
    base = Path(name).name
    if base in ('config.c', 'config.h'):
        return 'cfg-core'
    if base.startswith('sau_'):
        return 'cfg-sau'
    if base.startswith(('dubbing_engine_control', 'dubbing_resident_launch', 'local_embedding')):
        return 'cfg-sys'
    return 'cfg-audit'


def classify(name, value, context):
    base = Path(name).name
    if name.startswith(('deploy/', 'backend/c/deploy/', 'config/')) or base.endswith('.example'):
        if base.endswith(('.service', '.conf', '.rules', '.timer', '.target', '.example')):
            return 'CONFIG-FILE', 'Deployment configuration value: edit this file for the target host; not compiled code'
        if base.endswith('.md'):
            return 'KEEP-DOCUMENTATION', 'Illustrative operator command/path; substitute target installation values'
        if base.startswith(('test.', 'smoke.')):
            return 'KEEP-FIXTURE', 'Bounded deployment test data or interpreter/shebang ABI'
        if context.startswith('#!'):
            return 'KEEP-INTERPRETER', 'OS shebang interpreter discovery; replace shebang/install wrapper for another OS'
        if value in KEYS:
            return 'CONFIGURED', KEYS[value]
        if value.startswith(('/proc/', '/sys/', '/dev/')):
            return 'KEEP-KERNEL-ABI', 'Kernel device/procfs/sysfs API, not an application installation path'
        return 'KEEP-STRUCTURE', 'Configured release-relative artifact path, OS interpreter or sanitized child environment; inspect source context'
    if value in TOOLS:
        return 'CONFIGURED-OR-ARGV0', TOOLS[value]
    if base == 'system_resource_runtime.c' and value == '/run':
        return 'CONFIGURED', 'GPU_READINESS_PATH (formerly fixed parent /run)'
    if value == '/DATA/youdub-runtime' and base == 'dubbing_worker.c':
        return 'CONFIGURED', 'YOUDUB_SHARED_RUNTIME_DIR (excluded shared runtime); target VIDEOROLL_V2_YOUDUB_RUNTIME'
    if value == '/dev/dri/renderD128':
        return 'CONFIGURED', ('SUBTITLE_INTEL_GPU_RENDER_DEVICE' if base == 'subtitle_intel_hardware.c' else 'INTEL_GPU_RENDER_DEVICE / projected env input')
    if value in KEYS:
        return 'CONFIGURED', KEYS[value]
    if value.startswith(('/proc/', '/sys/', '/dev/')) or value in ('/proc', '/sys', '/dev', '/etc/hostname'):
        return 'KEEP-KERNEL-ABI', 'Linux fd pin/self re-exec/device/cgroup/identity/namespace API; must not become caller-selected files'
    if value.startswith('/tmp/vr-') or value == '/var/run/postgresql/.s.PGSQL.5432':
        return 'KEEP-FIXTURE', 'Synthetic-only namespace/intake fixture admission prefix or exact fixture DB socket; changing it weakens test isolation'
    if value in ('/usr', '/usr/bin', '/usr/local/bin', '/bin', '/nonexistent'):
        if base == 'system_resource_probe.c' and value in ('/usr', '/usr/bin'):
            return 'CONFIGURED', 'DF_PATH / NVIDIA_SMI_PATH / INTEL_GPU_TOP_PATH; generalized trusted-ancestor checks replace fixed /usr/bin'
        return 'KEEP-SAFETY-ENV', 'Sanitized child PATH/nonexistent HOME; executable itself comes from explicit runtime config; not host application data'
    if value == '/':
        return 'KEEP-ROOT', 'Filesystem root, URL root or neutral child cwd; structural/security constant'
    first = value.lstrip('/').split('/', 1)[0].split('?', 1)[0]
    if first in ROUTES or name.endswith('legacy_routes.c'):
        return 'KEEP-API', 'HTTP/WS or upstream API route is an interface contract, not a filesystem deployment path'
    if value.startswith(('/opt/', '/DATA/', '/models/', '/usr/', '/var/', '/run/', '/4t/')):
        return 'REVIEW', 'Unmapped filesystem deployment path: requires explicit review'
    return 'KEEP-STRUCTURE', 'Relative join suffix, object-storage key suffix, JSON pointer, URL component or filename; see exact source context'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', default='cd910a8d')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    names = sorted(n for n in git(root, 'ls-tree', '-r', '--name-only', args.base).splitlines() if selected(n))
    rows = []
    current_unknown = []
    current_names = set(names) | {n for n in git(root, 'ls-files').splitlines() if selected(n)}
    for name in sorted(current_names):
        current_path = root / name
        if not current_path.is_file():
            continue
        for number, value, context in literals(name, current_path.read_text()):
            if classify(name, value, context)[0] == 'REVIEW':
                current_unknown.append((name, number, value))
    for name in names:
        before = git(root, 'show', f'{args.base}:{name}')
        current_path = root / name
        current = current_path.read_text() if current_path.is_file() else ''
        current_lines = current.splitlines()
        for number, value, context in literals(name, before):
            status, result = classify(name, value, context)
            locations = [str(i) for i, line in enumerate(current_lines, 1) if value in line]
            keys = re.findall(r'\b[A-Z][A-Z0-9_]+\b', result)
            needles = keys + ['vr_config_' + key.lower() for key in keys]
            resolutions = [str(i) for i, line in enumerate(current_lines, 1) if any(key in line for key in needles)]
            rows.append([name, number, value, status, result, owner(name), ','.join(locations), ','.join(resolutions), context])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('w', newline='') as file:
        writer = csv.writer(file, lineterminator='\n')
        writer.writerow(['source_file', 'baseline_line', 'before_literal', 'after_status', 'configuration_key_or_retention_reason', 'owner', 'current_literal_lines', 'current_configuration_lines', 'baseline_context'])
        writer.writerows(rows)
    counts = collections.Counter(row[3] for row in rows)
    print(f'{len(names)} files scanned, {len(rows)} path/tool occurrences; {dict(sorted(counts.items()))}')
    unknown = [row for row in rows if row[3] == 'REVIEW']
    for row in unknown:
        print('REVIEW', row[:3])
    for row in current_unknown:
        print('CURRENT-REVIEW', row)
    return bool(unknown or current_unknown)


if __name__ == '__main__':
    raise SystemExit(main())
