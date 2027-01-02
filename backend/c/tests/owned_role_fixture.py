"""Shared owned process roles for isolated differential fixtures."""
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import time
from uuid import uuid4

import dubbing_retry_completion_differential as owned
from knowledge_canonical_get_differential import PATH


class OwnedRole(owned.OwnedApi):
    """B88 process identity/reaper, adapted for the port-printing C driver,
    unmodified Rust role, and exact Docker interactive SQL lock holder."""
    def __init__(self,root,env,argv,*,port=0,pipe=False,interactive=False):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        self.traced=not interactive
        trace=root/"trace"
        if self.traced:
            self.strace_exe=str(Path(shutil.which("strace",path=PATH)).resolve(strict=True))
            self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                      "-o",str(trace),*argv]
        else:
            self.strace_exe=str(Path(argv[0]).resolve(strict=True))
            self.cmd=[self.strace_exe,*argv[1:]]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        log=None if pipe else (root/"api.log").open("wb")
        try:
            proc=subprocess.Popen(self.cmd,env=env,stdout=subprocess.PIPE if pipe else log,
                  stderr=subprocess.DEVNULL if pipe else log,
                  stdin=subprocess.PIPE if interactive else subprocess.DEVNULL,start_new_session=True)
        except BaseException:
            if log:log.close()
            raise
        self.instance=(proc,proc.stdout if pipe else log,port,trace,argv)
        self.leader=owned.proc_stat(proc.pid)

    def require_live(self):
        assert owned.await_exact_identity(self.identity_probe,30,lambda:time.sleep(.05)) is True
        assert self.identity_probe() is True

    def read_line(self,cap,seconds):
        self.require_live()
        proc=self.instance[0]
        raw=b"";deadline=time.monotonic()+seconds
        while not raw.endswith(b"\n"):
            assert len(raw)<cap and time.monotonic()<deadline
            assert select.select([proc.stdout],[],[],max(0,deadline-time.monotonic()))[0]
            byte=os.read(proc.stdout.fileno(),1)
            assert byte
            raw+=byte
        return raw

    def read_port(self):
        raw=self.read_line(7,12)
        assert re.fullmatch(rb"[1-9][0-9]{0,4}\n",raw)
        port=int(raw);assert 1<=port<=65535
        self.require_live()
        return port

    def finish(self,pg):
        proc=self.instance[0]
        if proc.stdin is not None and not proc.stdin.closed:proc.stdin.close()
        self.stop()
        assert self.absent
        if self.traced:
            self.trace(pg)
            trace=self.instance[3]
            files=list(trace.parent.glob(trace.name+".*"));assert files
            for file in files:
                assert file.is_file() and not file.is_symlink()
                tid=file.name[len(trace.name)+1:]
                assert re.fullmatch(r"[1-9][0-9]*",tid)
                assert not Path("/proc",tid).exists(),"owned trace PID/TID absence unproved"


class RoleOwner:
    def __init__(self,root,pg):
        self.root=root;self.pg=pg;self.uncertain=False
        self.roles=[]

    def launch(self,env,argv,**kw):
        # Failed startup after a possible spawn cannot authorize removal of
        # the private database/root by path alone.
        assert self.pg.container and self.pg.inspect()==self.pg.container
        path=self.root/("role-"+uuid4().hex);path.mkdir()
        try:
            role=OwnedRole(path,env,argv,**kw)
        except BaseException:
            self.uncertain=True;raise
        self.roles.append(role)
        return role

    def finish(self,role):
        try:role.finish(self.pg)
        except BaseException:
            self.uncertain=True;raise
        self.roles.remove(role)

    def close(self):
        errors=[]
        for role in list(reversed(self.roles)):
            if not role.attempted:
                try:self.finish(role)
                except BaseException as exc:errors.append(exc)
        if self.roles or self.uncertain:
            raise RuntimeError("owned role cleanup remains unproved; retain PG/root") from (errors[0] if errors else None)
