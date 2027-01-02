#!/usr/bin/env python3
"""Private file-only coverage; never use a configured storage root or DB."""
import argparse
import fcntl
import os
from pathlib import Path
import resource
import select
import signal
import subprocess
import tempfile
import time
import uuid


def uid():
    return str(uuid.uuid4())


def partial():
    return uid() + ".vr2-upload.partial"


def aged(path, age=90000):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    path.write_bytes(b"upload")
    stamp = time.time_ns() - age * 10**9
    os.utime(path, ns=(stamp, stamp))
    return path


def exercise(build, tmp):
    cli = build / "videoroll-c"
    storage = tmp / "storage"
    storage.mkdir()
    env = {"VIDEOROLL_V2_STORAGE_ROOT": str(storage)}

    def tick(count, root=storage, error=0):
        result = subprocess.run([cli, "abandoned-upload-gc-tick"], cwd=tmp, timeout=5,
                                env={"VIDEOROLL_V2_STORAGE_ROOT": str(root)},
                                capture_output=True, text=True)
        assert result.returncode == error, result
        if count is not None:
            assert result.stdout == f"abandoned_uploads_removed={count}\n", result

    tick(0)
    assert not list(storage.iterdir())
    artifacts = storage / "v2/artifacts"
    task = artifacts / uid()
    stale = aged(task / partial())
    # fds 0..2 + root/v2/artifacts/task. Fail the partial open, then the
    # directory identity recheck, without changing the parent's limits.
    for limit in (7, 8):
        result = subprocess.run([cli, "abandoned-upload-gc-tick"], cwd=tmp, env=env,
                                preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (limit, limit)),
                                capture_output=True, text=True, timeout=5)
        assert result.returncode == 1 and 'Too many open files' in result.stderr, result
        assert stale.exists() and result.stdout == 'abandoned_uploads_removed=0\n'
    held = aged(task / partial())
    protected = [aged(task / partial(), 3600), aged(task / partial(), -90),
                 aged(task / "file.vr2-upload.partial"), aged(task / (partial() + ".bak")),
                 aged(task / (uid() + ".cover-uploading")), aged(task / (uid() + ".mp4")),
                 aged(task / "source.mp4.part"), aged(task / uid() / partial()),
                 aged(artifacts / "bad-task" / partial()), aged(artifacts / partial()),
                 aged(storage / ".partial" / partial()),
                 aged(storage / "v2/render" / uid() / ("remote-" + uid() + ".uploading")),
                 aged(storage / "v2/render" / uid() / partial())]
    outside = aged(tmp / "outside" / partial())
    file_link = task / partial()
    file_link.symlink_to(outside)
    task_link = artifacts / uid()
    task_link.symlink_to(outside.parent, target_is_directory=True)
    fifo = task / partial()
    os.mkfifo(fifo)
    os.utime(fifo, (1, 1))
    hard = aged(task / partial())
    os.link(hard, tmp / "linked")
    shared = aged(task / partial())
    shared.chmod(0o666)
    unsafe = aged(artifacts / uid() / partial())
    unsafe.parent.chmod(0o777)
    eligible = [shared, unsafe]
    protected += [hard, outside]
    if os.geteuid() == 0:
        foreign = aged(task / partial())
        os.chown(foreign, 65534, -1)
        eligible.append(foreign)

    for bad in ["", "storage", str(tmp) + "/./storage", str(storage) + "/../storage"]:
        tick(None, bad, 2)
    for path, target in [(tmp / "alias", storage), (tmp / "parent", tmp),
                         (tmp / "other/v2", storage / "v2"),
                         (tmp / "third/v2/artifacts", artifacts)]:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.symlink_to(target, target_is_directory=True)
    for bad in [tmp / "alias", tmp / "parent/storage", tmp / "other", tmp / "third"]:
        tick(0, bad, 1)
    assert stale.exists() and held.exists()

    forms = [uuid.uuid4().hex, "{" + uid().upper() + "}", "URN:UUID:" + uid()]
    variants = [aged(artifacts / s / (s + ".vr2-upload.partial")) for s in forms]
    with held.open("r+b") as handle:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        tick(1 + len(variants) + len(eligible))
        tick(0)
        assert held.exists() and not stale.exists() and not any(p.exists() for p in variants)
        assert not any(p.exists() for p in eligible)
    tick(1)
    assert not held.exists()
    batch = [aged(task / partial()) for _ in range(503)]
    tick(500)
    assert sum(p.exists() for p in batch) == 3
    tick(3)
    tick(0)
    for sig in [signal.SIGINT, signal.SIGTERM]:
        due = aged(task / partial())
        proc = subprocess.Popen([cli, "abandoned-upload-gc"], cwd=tmp, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0]
            assert proc.stdout.readline() == "abandoned_uploads_removed=1\n"
            assert not due.exists()
            proc.send_signal(sig)
            assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    assert all(p.read_bytes() == b"upload" for p in protected)
    assert file_link.is_symlink() and task_link.is_symlink() and fifo.is_fifo()
    result = subprocess.run([build / "abandoned-upload-offline"], cwd=tmp, env={},
                            check=True, capture_output=True, text=True, timeout=10)
    assert result.stderr.count("cleanup deferred:") == 1, result
    assert result.stdout.count("abandoned_uploads_removed=1") == 1, result


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="vr-abandoned-") as directory:
        exercise(args.build.resolve(), Path(directory))
    print("abandoned upload GC: private CLI, lock lifecycle, race and cadence fixtures passed")
