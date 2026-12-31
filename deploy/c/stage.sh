#!/bin/sh
# Stage a NEW release only. Never replace files in a running installation.
set -eu
[ "$#" = 2 ] || { echo "usage: $0 BUILD_DIR NEW_BIN_DIR" >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
sh "$here/../../backend/c/tools/build-backend.sh" "$1"
umask 022 # service users must be able to traverse the root-owned release
mkdir -- "$2"
mkdir -p -- "$2/scripts/native"
install -m 755 "$1/videoroll-c" "$1/videoroll-c-inference" "$2/"
install -m 644 "$1/scripts/native/cuda_asr.py" "$1/scripts/native/gpu_cooperative.py" "$2/scripts/native/"
install -m 644 "$here/preflight.py" "$2/"
echo "Staged only: run python3 $2/preflight.py as the subtitle worker user before promotion."
