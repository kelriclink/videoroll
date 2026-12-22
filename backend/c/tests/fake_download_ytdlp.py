#!/usr/bin/env python3
"""Offline yt-dlp stand-in for the C streaming attempt test."""

import json
import os
import pathlib
import sys


args = sys.argv[1:]
log = os.environ.get("VIDEOROLL_FAKE_YTDLP_ARGS")
if log:
    with pathlib.Path(log).open("a", encoding="utf-8") as stream:
        stream.write(json.dumps(args) + "\n")
if args == ["--version"]:
    print("2025.06.09")
    raise SystemExit(0)
required = ("--ignore-config", "--no-playlist", "--continue", "--no-overwrites",
            "--newline", "--progress-template", "--concurrent-fragments",
            "--write-info-json", "--merge-output-format")
for flag in required:
    if flag not in args:
        print(f"missing expected argument {flag}", file=sys.stderr)
        raise SystemExit(2)
progress = args[args.index("--progress-template") + 1]
if "download:vr2p\t" not in progress or "downloaded_bytes,total_bytes" not in progress:
    print("unexpected progress template", file=sys.stderr)
    raise SystemExit(2)
if args[args.index("--concurrent-fragments") + 1] != "8":
    print("unexpected fragment concurrency", file=sys.stderr)
    raise SystemExit(2)
output = args[args.index("-o") + 1].replace("%(ext)s", "mp4")
path = pathlib.Path(output)
path.parent.mkdir(parents=True, exist_ok=True)
if "/native/source.mp4" in output and "--extractor-args" not in args:
    path.with_name("source.mp4.part").write_bytes(b"resumable-native-partial")
    print("ERROR: requested format is not available", file=sys.stderr)
    raise SystemExit(1)
if "/native-tv-android-web/source.mp4" in output and "--extractor-args" not in args:
    print("missing player-client fallback", file=sys.stderr)
    raise SystemExit(2)
if "--extractor-args" in args and args[args.index("--extractor-args") + 1] != \
        "youtube:player_client=tv,android_sdkless,web":
    print("unexpected player-client fallback", file=sys.stderr)
    raise SystemExit(2)
path.write_bytes(b"offline-video-fixture")
print('vr2total\t[{"format_id":"18","filesize":4096}]\t60')
print('[download] vr2p\t{"status":"downloading","downloaded_bytes":2048,'
      '"total_bytes":4096,"speed":2048.0,"eta":1}\t"18"\t[]')
print('[download] vr2p\t{"status":"finished","downloaded_bytes":4096,'
      '"total_bytes":4096,"speed":null,"eta":null}\t"18"\t[]')
