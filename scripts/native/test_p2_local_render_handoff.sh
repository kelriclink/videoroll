#!/usr/bin/env bash
# Isolated integration test: simulate completed audio, use real VAAPI + PG.
# Usage: test_p2_local_render_handoff.sh /path/to/rust-test-binary
set -euo pipefail
testbin="$(realpath "$1")"
device="${INTEL_GPU_RENDER_DEVICE:-/dev/dri/renderD128}"
storage="${VIDEOROLL_TEST_PRODUCTION_STORAGE:-/DATA/videoroll/data/storage/objects}"
test -x "$testbin"
test -c "$device"
lock="$storage/.hardware-admission-v1/drm-$(stat -c %r "$device")-render.lock"
test -f "$lock"
exec 9<>"$lock"
flock -n -x 9 || { echo "Production renderer active; isolated test skipped"; exit 75; }
work=$(mktemp -d)
name="vr-test-p2-render-$$"
created=0
cleanup(){ if [[ "$created" == 1 ]]; then docker stop "$name" >/dev/null 2>&1 || true; fi; rm -rf -- "$work"; }
trap cleanup EXIT
mkdir -p "$work/storage" "$work/runtime"
ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc2=s=320x240:r=25 -f lavfi -i sine=frequency=440:sample_rate=48000 -t 9 -c:v libx264 -threads 2 -pix_fmt yuv420p -c:a aac -ac 2 "$work/source.mp4"
ffmpeg -hide_banner -loglevel error -f lavfi -i sine=frequency=600:sample_rate=48000 -t 9 -ac 2 -c:a pcm_s16le "$work/voice.wav"
ffmpeg -hide_banner -loglevel error -i "$work/voice.wav" -c:a aac -b:a 192k "$work/mixed.m4a"
cat > "$work/bridge.py" <<'PY'
import sys,os,json,shutil,uuid
from pathlib import Path
root=Path(os.environ["VIDEOROLL_YOUDUB_RUNTIME"])
mode=sys.argv[1]
with (root/"test-calls.log").open("a") as f:f.write(mode+"\n")
if mode=="--prepare":
    print(json.dumps({"ok":True}));sys.exit()
id=str(uuid.UUID(sys.argv[sys.argv.index("--task-id")+1]))
session=root/"fixture"/id
receipt=session/"receipt.json"
if mode=="--status":
    if not receipt.is_file():
        print("VIDEOROLL_YOUDUB_TASK_NOT_FOUND",file=sys.stderr);sys.exit(44)
    print(receipt.read_text());sys.exit()
assert mode=="--create",f"unexpected attempt to invoke inference: {mode}"
assert "--audio-only" in sys.argv
srt=Path(sys.argv[sys.argv.index("--srt")+1])
upload=root/"workfolder"/"_uploads"/id/"subtitle"
upload.mkdir(parents=True)
(session/"tmp").mkdir(parents=True)
(session/"metadata").mkdir()
shutil.copyfile(srt,upload/"translated.srt")
shutil.copyfile(srt,session/"metadata"/"subtitles.zh.srt")
shutil.copyfile(root.parent/"voice.wav",session/"tmp"/"audio_dubbing.wav")
shutil.copyfile(root.parent/"mixed.m4a",session/"tmp"/"audio_mixed.m4a")
v={"id":id,"status":"succeeded","audio_only":True,"current_stage":"merge_video",
   "stages":[{"name":"tts","status":"succeeded","progress":100},{"name":"merge_video","status":"succeeded","progress":100}],
   "mixed_audio":str(session/"tmp"/"audio_mixed.m4a"),"voice_audio":str(session/"tmp"/"audio_dubbing.wav"),"aligned_srt":str(session/"metadata"/"subtitles.zh.srt")}
receipt.write_text(json.dumps(v));print(json.dumps(v))
PY
password=$(python3 -c 'import secrets;print(secrets.token_hex(16))')
docker run --rm -d --name "$name" -e POSTGRES_PASSWORD="$password" -e POSTGRES_DB=videoroll_test -p 127.0.0.1::5432 pgvector/pgvector:pg18 >/dev/null
created=1
for i in $(seq 1 30); do if docker exec "$name" pg_isready -U postgres -d videoroll_test >/dev/null 2>&1; then break; fi; sleep 1; done
port=$(docker port "$name" 5432/tcp | cut -d: -f2)
url="postgresql://postgres:$password@127.0.0.1:$port/videoroll_test"
env -i PATH="$PATH" HOME="$work" \
 DATABASE_URL="$url" VIDEOROLL_TEST_YOUDUB_LOCAL_DB_URL="$url" \
 VIDEOROLL_V2_STORAGE_ROOT="$work/storage" VIDEOROLL_V2_INTERNAL_TOKEN=isolated-render-fixture-only-no-network \
 VIDEOROLL_TEST_YOUDUB_LOCAL_RUNTIME="$work/runtime" VIDEOROLL_TEST_YOUDUB_LOCAL_VIDEO="$work/source.mp4" \
 VIDEOROLL_V2_YOUDUB_PYTHON=/usr/bin/python3 VIDEOROLL_V2_YOUDUB_BRIDGE="$work/bridge.py" \
 VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL=1 VIDEOROLL_V2_DUBBING_BACKEND=youdub \
 INTEL_GPU_RENDER_DEVICE="$device" VIDEOROLL_V2_FFMPEG=/usr/bin/ffmpeg VIDEOROLL_V2_FFPROBE=/usr/bin/ffprobe \
 "$testbin" youdub_local_render_real_postgres_video --nocapture --test-threads=1
python3 - "$work/runtime/test-calls.log" <<'PY'
import sys
calls=open(sys.argv[1]).read().splitlines()
assert calls.count("--create")==1 and calls.count("--prepare")==1,calls
assert set(calls)<=set(["--prepare","--create","--status"]),calls
print("PASS native handoff executes create once, no inference on continuation or output replay",calls)
PY
