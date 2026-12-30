#!/usr/bin/env python3
"""Build and run the mock-registry dubbing timeline fixture, entirely offline."""

from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = r"""
.PHONY: test
test:
	$(CC) -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -Werror \
	    -Iinclude -Ithird_party/yyjson/src -ffunction-sections -fdata-sections -Wl,--gc-sections \
	    tests/dubbing_timeline.c src/services/dubbing_timeline.c src/services/subtitle_srt_codec.c \
	    src/services/subtitle_external_transcript.c src/infra/storage/safe_read.c \
	    src/infra/crypto/openssl.c src/app/error.c third_party/yyjson/src/yyjson.c \
	    -licuuc -lcrypto -lm -o "$(BIN)"
	"$(BIN)"
"""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="vr-timeline-", dir="/tmp") as tmp:
        subprocess.run(
            ["make", "-s", "-j1", "-f", "-", f"BIN={tmp}/fixture", "test"],
            cwd=ROOT, input=BUILD, text=True, check=True, timeout=120,
        )
