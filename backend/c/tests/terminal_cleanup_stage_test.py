"""Recoverable terminal staging, exercised only under temporary directories."""
from pathlib import Path
import json
import os
import signal
import subprocess
import tempfile

BIN=Path(os.environ["VIDEOROLL_C_TEST_BINARY"]).parent/"vr_terminal_cleanup_stage_core_test"
TASK="a0000000-0000-4000-8000-000000000001"
KEY=f"raw/{TASK}/video.dat"

def invoke(mode,root,*args,check=True):
    p=subprocess.run([str(BIN),mode,str(root),*args],capture_output=True,text=True)
    if check:
        assert p.returncode==0,(p.returncode,p.stderr)
        return json.loads(p.stdout)
    return p

def create(root,data=b"original"):
    path=root/KEY;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data);return path

with tempfile.TemporaryDirectory(prefix="vr-terminal-stage-") as temp:
    root=Path(temp)/"storage";root.mkdir()
    path=create(root)
    original=path.stat()
    stage=invoke("stage",root,KEY)
    assert stage["result"]==0 and stage["moved"] and not path.exists(),stage
    assert stage["released"]==original.st_blocks*512
    assert invoke("restore",root,stage["name"])["ok"]
    assert path.read_bytes()==b"original"

    stage=invoke("stage",root,KEY)
    assert invoke("discard",root,stage["name"])["ok"] and not path.exists()
    assert invoke("recover",root)["ok"]

    path=create(root,b"recover-me")
    killed=invoke("kill",root,KEY,check=False)
    assert killed.returncode==-signal.SIGKILL and not path.exists(),killed
    assert invoke("recover",root)["ok"] and path.read_bytes()==b"recover-me"

    killed=invoke("kill",root,KEY,check=False)
    assert killed.returncode==-signal.SIGKILL and not path.exists()
    path.write_bytes(b"replacement")
    assert not invoke("recover",root)["ok"]
    assert path.read_bytes()==b"replacement"
    stages=list((root/".videoroll-terminal-cleanup").iterdir())
    assert len(stages)==1 and (stages[0]/"content").read_bytes()==b"recover-me"
    path.unlink()
    assert invoke("recover",root)["ok"] and path.read_bytes()==b"recover-me"

    killed=invoke("kill",root,KEY,check=False)
    assert killed.returncode==-signal.SIGKILL
    parent=path.parent
    moved_parent=parent.with_name(parent.name+"-old")
    parent.rename(moved_parent)
    parent.mkdir()
    assert not invoke("recover",root)["ok"] and not path.exists()
    assert list((root/".videoroll-terminal-cleanup").glob("*/content"))
    parent.rmdir()
    moved_parent.rename(parent)
    assert invoke("recover",root)["ok"] and path.read_bytes()==b"recover-me"

    path.unlink()
    outside=root.parent/"outside";outside.write_bytes(b"external")
    path.symlink_to(outside)
    assert invoke("stage",root,KEY)["result"]==2 and outside.read_bytes()==b"external"
    assert invoke("stage",root,"../outside")["result"]==2
    path.unlink()
    path=create(root,b"linked")
    other=root/"other";os.link(path,other)
    stage=invoke("stage",root,KEY)
    assert stage["result"]==0 and stage["released"]==0
    assert invoke("discard",root,stage["name"])["ok"] and other.read_bytes()==b"linked"

    # Unknown content in a journal directory is preserved for inspection.
    q=root/".videoroll-terminal-cleanup"
    unknown=q/"unknown";unknown.mkdir(mode=0o700)
    (unknown/"unrecognized").write_bytes(b"do-not-delete")
    assert not invoke("recover",root)["ok"] and (unknown/"unrecognized").exists()
print("PASS terminal staged restore, commit, crash, collision, links and unsafe journal")
