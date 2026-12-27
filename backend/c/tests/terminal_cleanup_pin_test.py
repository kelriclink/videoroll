"""A replaced root path must not redirect a pinned cleanup."""
from pathlib import Path
import os
import subprocess
import tempfile

binary=Path(os.environ["VIDEOROLL_C_TEST_BINARY"]).parent/"vr_terminal_cleanup_pin_core_test"
task="a0000000-0000-4000-8000-000000000001"
key=f"raw/{task}/own.dat"
with tempfile.TemporaryDirectory(prefix="vr-terminal-pin-") as directory:
    base=Path(directory)
    root=base/"storage"
    original=root/key
    original.parent.mkdir(parents=True)
    original.write_bytes(b"original")
    p=subprocess.Popen([str(binary),str(root),task,key],stdin=subprocess.PIPE,
                       stdout=subprocess.PIPE,text=True)
    assert p.stdout.readline().strip()=="ready"
    moved=base/"original"
    root.rename(moved)
    replacement=root/key
    replacement.parent.mkdir(parents=True)
    replacement.write_bytes(b"replacement")
    out,_=p.communicate("\n",timeout=10)
    assert p.returncode==0 and out.strip()=="1 1 0",(p.returncode,out)
    assert not (moved/key).exists()
    assert replacement.read_bytes()==b"replacement"
print("PASS pinned terminal scan and removal remain on original storage root")
