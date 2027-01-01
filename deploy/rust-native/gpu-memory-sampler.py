#!/usr/bin/python3
"""Publish only i915 local-memory counters, without exposing debugfs."""
import os
import pathlib
import re
import time

ROOT = pathlib.Path(os.getenv('GPU_MEMORY_SAMPLE_DIR') or '/run/videoroll-gpu-memory')
if not ROOT.is_absolute():
    raise ValueError('GPU_MEMORY_SAMPLE_DIR must be absolute')
CARD = re.compile(r'card([0-9]+)\Z')
LOCAL = re.compile(r'(?m)^local0:[^\n]*\n((?:[ \t][^\n]*\n)+)')


def sample():
    for card in pathlib.Path('/sys/class/drm').iterdir():
        match = CARD.fullmatch(card.name)
        if not match:
            continue
        try:
            if (card / 'device/driver').resolve(strict=True).name != 'i915':
                continue
            pci = (card / 'device').resolve(strict=True).name
            if not re.fullmatch(r'[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]', pci):
                continue
            raw = (pathlib.Path('/sys/kernel/debug/dri') / match.group(1) / 'i915_gem_objects').read_text()
            local = LOCAL.search(raw)
            if not local:
                continue
            size = re.search(r'(?m)^\s*size:\s*(\d+)\s*$', local[1])
            usage = re.search(r'(?m)^\s*usage:\s*(\d+)\s*$', local[1])
            if not size or not usage:
                continue
            total = int(size[1]) * os.sysconf('SC_PAGE_SIZE')
            used = int(usage[1])
            if not 0 <= used <= total or total == 0:
                continue
            dst = ROOT / pci
            tmp = ROOT / (pci + '.next')
            with tmp.open('w') as f:
                f.write(f'{total} {used}\n')
            tmp.chmod(0o644)
            tmp.replace(dst)
        except (OSError, ValueError):
            # A missing/unreadable device stops receiving fresh samples.
            continue


if __name__ == '__main__':
    while True:
        sample()
        time.sleep(1)
