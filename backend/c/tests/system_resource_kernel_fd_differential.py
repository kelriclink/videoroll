#!/usr/bin/env python3
"""Actual pinned Linux kernel-FD admission; private new proc instance.
No real host metrics, GPU, cgroup writes, or production route.
"""
import os,subprocess,sys
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_kernel_fd_test"
def main():
    mnt=os.readlink("/proc/self/ns/mnt");pid=os.readlink("/proc/self/ns/pid")
    subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private",
        "--pid","--fork","--mount-proc",str(C),mnt,pid],check=True,timeout=20)
    assert os.readlink("/proc/self/ns/mnt")==mnt and os.readlink("/proc/self/ns/pid")==pid
if __name__=="__main__":main()
