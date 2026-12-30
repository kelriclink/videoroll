#!/usr/bin/env python3
"""Run directly: private serial build, synthetic media, no DB/server/network."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

C = Path(__file__).resolve().parents[1]


def run(*args):
    return subprocess.run(args, check=True, timeout=45, stdout=subprocess.PIPE).stdout


def build(root):
    sources = ('dubbing_local', 'dubbing_handoff', 'dubbing_bridge', 'dubbing_progress_projection',
               'download_reuse', 'render_input', 'subtitle_srt_codec')
    run('cc', '-std=c17', '-ffunction-sections', '-fdata-sections', '-I', C/'include',
        '-I', C/'src/services', '-I', C/'third_party/yyjson/src', C/'tests/dubbing_local_fixture.c',
        *(C/f'src/services/{name}.c' for name in sources), C/'src/infra/storage/safe_read.c',
        C/'src/infra/json.c', C/'src/app/error.c', C/'third_party/yyjson/src/yyjson.c',
        '-Wl,--gc-sections', '-o', root/'test', '-lcrypto', '-licuuc', '-lm')


def check(root):
    store, runtime = root/'store', root/'runtime'
    store.mkdir()
    runtime.mkdir()
    p1, aligned = store/'p1.mkv', runtime/'aligned.srt'
    sub = '1\n00:00:00,000 --> 00:00:00,800\n'
    aligned.write_text(sub+'新配音\n')
    old = store/'old.srt'
    old.write_text(sub+'旧字幕\n')
    ff = ['ffmpeg', '-v', 'error', '-nostdin']
    run(*ff, '-f', 'lavfi', '-i', 'testsrc2=s=160x120:r=25:d=2',
        '-f', 'lavfi', '-i', 'sine=frequency=440:duration=2', '-i', old,
        '-c:v', 'mpeg4', '-threads', '1', '-c:a', 'aac', '-c:s', 'srt', p1)
    mixed, voice = runtime/'mixed.m4a', runtime/'voice.wav'
    for path, freq in [(mixed, 880), (voice, 220)]:
        run(*ff, '-f', 'lavfi', '-i', f'sine=frequency={freq}:duration=1', path)
    status = dict(status='succeeded', audio_only=True, mixed_audio=str(mixed),
                  voice_audio=str(voice), aligned_srt=str(aligned))

    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest()

    def packets(path, track):
        return run(*ff, '-i', path, '-map', f'0:{track}:0', '-c', 'copy', '-f', 'hash', '-')

    def attempt(mode='ok', soft=False, sha=None, expected=(), **changes):
        pin = json.dumps(dict(local_render_profile=dict(burn_in=not soft, soft_sub=soft), local_font_scale=100))
        (runtime/'pin.json').write_text(pin)
        r = subprocess.run([root/'test', mode, store, runtime, pin, sha or digest(p1),
                            str(p1.stat().st_size), json.dumps(status | changes), *expected],
                           timeout=20, cwd=root, capture_output=True, text=True)
        assert r.returncode == (0 if mode in ('ok', 'handoff') else 1), (mode, r)
        assert not list(store.rglob('.vr-new-*'))
        if mode == 'handoff':
            return r.stdout.split()
        if mode == 'ok':
            key, checksum, size = r.stdout.split()
            out = store/key
            assert digest(out) == checksum and out.stat().st_size == int(size)
            return out
        assert r.stderr.strip(), r
        if mode == 'cancel':
            assert 'lease lost during mux' in r.stderr

    attempt('bad', sha='0'*64)
    attempt('bad', mixed_audio=str(p1))
    attempt('bad', mixed_audio=str(runtime/'..'/'store'/'p1.mkv'))
    (runtime/'alias').symlink_to(mixed)
    attempt('bad', mixed_audio=str(runtime/'alias'))
    attempt('bad', voice_audio=str(aligned))
    attempt('bad', aligned_srt=str(voice))
    attempt('bad', mixed_audio=str(mixed)+'\x00suffix')
    blocker = root/'block-mux'
    blocker.write_text('#!/usr/bin/python3\nimport signal\nopen("mux.started", "w").close()\nsignal.pause()\n')
    blocker.chmod(0o700)
    attempt('cancel')
    attempt('changed')
    attempt('rollback', soft=True)
    # The fixture captures the real handoff hashes and simulates a zero-row
    # proof UPDATE on mismatch. All replacements are otherwise valid media.
    hashes = attempt('handoff')
    assert hashes == [digest(path) for path in (mixed, voice, aligned)]
    for path in (mixed, voice, aligned):
        original = path.read_bytes()
        if path == aligned:
            path.write_text(sub+'替换字幕\n')
        else:
            run(*ff, '-y', '-f', 'lavfi', '-i', 'sine=frequency=660:duration=1', path)
        attempt('swapped', expected=hashes)
        path.write_bytes(original)
    assert not list((store/'v2').rglob('job.*'))
    for soft in [False, True]:
        out = attempt(soft=soft, expected=hashes)
        meta = json.loads(run('ffprobe', '-v', 'error', '-show_streams', '-show_format', '-of', 'json', out))
        streams = meta['streams']
        assert [s['codec_type'] for s in streams] == ['video', 'audio'] + ['subtitle'] * soft
        assert abs(float(meta['format']['duration'])-2.0) < .06
        assert packets(out, 'v') == packets(p1, 'v')
        assert packets(out, 'a') == packets(mixed, 'a') != packets(p1, 'a')
        if soft:
            assert streams[2]['tags']['language'] == 'chi'
            srt = run(*ff, '-i', out, '-map', '0:s:0', '-f', 'srt', '-').decode()
            assert '新配音' in srt and '旧字幕' not in srt
        inode = out.stat().st_ino
        attempt(soft=soft)
        attempt('rollback', soft=soft)
        assert out.stat().st_ino == inode
        out.write_bytes(b'foreign')
        attempt('bad', soft=soft)
        assert out.read_bytes() == b'foreign'
    print('PASS P2: handoff hashes, three replacements, copied tracks, subtitles, duration, unsafe inputs, rollback and replay')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='vr-p2-') as tmp:
        build(Path(tmp))
        check(Path(tmp))
