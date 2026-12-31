#!/usr/bin/env python3
"""Inventory only. Never deserialize or print transcript contents."""
import argparse
import collections
import os
from pathlib import Path
import stat
import uuid


def inventory(root, task, job):
    path = root.resolve(strict=True)
    for part in ('v2', 'sub', str(task), str(job), 'work'):
        path /= part
        if not stat.S_ISDIR(path.lstat().st_mode):
            raise ValueError(f'not a real directory: {path}')
    counts = collections.Counter()
    for entry in os.scandir(path):
        if not entry.is_file(follow_symlinks=False) or not entry.stat(follow_symlinks=False).st_size:
            counts['inspect_nonfile_or_empty'] += 1
        elif entry.name.startswith('asr-') and entry.name.endswith('.json'):
            counts['asr'] += 1
        elif entry.name.endswith('.progress.json'):
            counts['partial'] += 1
        elif entry.name.startswith('translation-video-context-'):
            counts['context'] += 1
        elif entry.name.startswith('translation-') and entry.name.endswith('.json'):
            counts['translation'] += 1
        else:
            counts['other'] += 1
    return dict(counts)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('storage_root', type=Path)
    parser.add_argument('task_id', type=uuid.UUID)
    parser.add_argument('job_id', type=uuid.UUID)
    args = parser.parse_args()
    print(args.task_id, inventory(args.storage_root, args.task_id, args.job_id))
