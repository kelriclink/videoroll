#!/usr/bin/env python3
"""Minimal ffprobe stand-in for testing completed-video discovery."""

import json
import sys


if not sys.stdin.buffer.read(1):
    raise SystemExit(1)
print(json.dumps({
    "format": {"duration": "61.5"},
    "streams": [{"codec_type": "video"}],
}))
