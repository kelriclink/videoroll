#!/usr/bin/env python3
"""Offline yt-dlp stand-in for youtube_metadata_fetch.py."""
import json
import os
import pathlib
import sys

arguments = sys.argv[1:]
if arguments == ["--version"]:
    print("2025.06.09")
    raise SystemExit(0)
if "-o" in arguments:
    if arguments and "failfail001" in arguments[-1]:
        print("offline fixture extractor failure", file=sys.stderr)
        raise SystemExit(1)
    output = arguments[arguments.index("-o") + 1].replace("%(ext)s", "mp4")
    path = pathlib.Path(output)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"downloaded-video-fixture")
    print('vr2total\t[{"format_id":"18","filesize":4096}]\t60')
    print('[download] vr2p\t{"status":"downloading","downloaded_bytes":2048,'
          '"total_bytes":4096,"speed":2048.0,"eta":1}\t"18"\t[]')
    print('[download] vr2p\t{"status":"finished","downloaded_bytes":4096,'
          '"total_bytes":4096,"speed":null,"eta":null}\t"18"\t[]')
    raise SystemExit(0)
if "--dump-single-json" in arguments:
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
