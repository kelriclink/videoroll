#!/usr/bin/env python3
"""Offline yt-dlp stand-in for youtube_metadata_fetch.py."""
import json
import os
import sys

arguments = sys.argv[1:]
log_path = os.environ.get("VIDEOROLL_YT_META_CALL_LOG")
if log_path:
    with open(log_path, "a", encoding="utf-8") as stream:
        stream.write(json.dumps(arguments, ensure_ascii=False) + "\n")
if "--" not in arguments or not arguments or arguments[-1] == "--":
    print("missing URL", file=sys.stderr)
    raise SystemExit(2)
print(json.dumps({
    "id": "abcdefghijk",
    "title": "\u00a0  Extracted 视频  \u3000",
    "description": "metadata from offline yt-dlp fixture",
    "webpage_url": "https://youtu.be/abcdefghijk",
    "uploader": "Fixture uploader",
    "upload_date": "20250102",
    "duration": 61.9,
}, ensure_ascii=False))
