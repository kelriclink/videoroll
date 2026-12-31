"""Linux-only offline supervisor test. No production main, DB or service code."""

import ctypes
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest


HERE = Path(__file__).resolve().parent
APP = HERE.parents[1] / "src" / "app"
GROUP = "VIDEOROLL_C_ENABLE_WORKER_GROUP"
GATES = {
    "VIDEOROLL_V2_ENABLE_SAU_PUBLISH": "true",
    "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI": "true",
    "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": "true",
    "VIDEOROLL_V2_C_PUBLISH_CLEANUP": "true",
}
ROLES = ("worker-maintenance", "auth-login-limit-gc", "storage-retention-worker",
         "publish-timeout-worker", "publish-batch-finished-worker", "publish-cleanup-worker",
         "social-reconcile-worker", "bili-p2-reconcile-worker")
RECOVERY = "worker-maintenance-with-reboot-recovery"


class WorkerGroup(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory(prefix="vr-worker-group-", dir="/tmp")
        cls.addClassCleanup(work.cleanup)
        cls.binary = Path(work.name) / "stub"
        subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion",
                        "-Wshadow", "-Wstrict-prototypes", "-Werror", "-I", APP,
                        "-I", APP.parents[1] / "include",
                        HERE / "fixture.c", APP / "worker_group.c", "-Wl,--wrap=fork",
                        "-o", cls.binary], env={"PATH": "/usr/bin:/bin", "TMPDIR": work.name},
                       check=True, timeout=20)

    def start(self, *roles, **extra):
        env = {GROUP: "true", **extra}  # No inherited credentials or connection settings.
        log = tempfile.TemporaryFile(dir=self.binary.parent)
        self.addCleanup(log.close)
        proc = subprocess.Popen(["bogus-argv-zero", "worker-group", *roles], executable=self.binary,
                                env=env, stdout=log, stderr=log, start_new_session=True)
        self.addCleanup(self.cleanup_group, proc)
        self.log = log
        return proc

    @staticmethod
    def cleanup_group(proc):
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=2)

    def events(self, kind):
        lines = os.pread(self.log.fileno(), 16384, 0).decode().splitlines()
        return [line.split()[1:] for line in lines if line.startswith(kind + " ")]

    def ready(self, proc, roles):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and proc.poll() is None:
            starts = self.events("start")
            if len(starts) == len(roles):
                self.assertCountEqual([name for _, name in starts], roles)
                return {name: int(pid) for pid, name in starts}
            time.sleep(0.01)
        self.fail(os.pread(self.log.fileno(), 16384, 0))

    def finish(self, proc, expected, forks):
        self.assertEqual(proc.wait(timeout=8), expected, os.pread(self.log.fileno(), 16384, 0))
        children = self.events("fork")
        self.assertEqual(len(children), forks)
        for (pid,) in children:
            with self.assertRaises(ProcessLookupError):
                os.kill(int(pid), 0)

    def test_invalid_before_first_fork(self):
        for value in ("", "TRUE", "1", "true ", "false"):
            self.finish(self.start(ROLES[0], **{GROUP: value}), 2, 0)
        for invalid in ((), ROLES * 2, (ROLES[0], ROLES[0]), (RECOVERY, ROLES[0]),
                        (ROLES[0], RECOVERY), (ROLES[1], RECOVERY)):
            self.finish(self.start(*invalid, **GATES), 2, 0)
        for invalid in ("", "all", "api", "worker-group", "--help", "worker-maintenance-tick",
                        "worker-reboot-recovery-tick", "historical-p2-worker", "render-receipt-worker",
                        "download-ordinary-local-worker", "youtube-home-worker", "abandoned-upload-gc",
                        "../worker-maintenance", "worker-maintenance;exit", "invalid\nrole"):
            self.finish(self.start(ROLES[0], invalid, **GATES), 2, 0)
        for gated in ROLES[4:]:
            self.finish(self.start(ROLES[0], gated), 2, 0)
        for missing in ("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "VIDEOROLL_V2_C_PUBLISH_CLEANUP"):
            env = {key: value for key, value in GATES.items() if key != missing}
            self.finish(self.start(ROLES[0], "publish-cleanup-worker", **env), 2, 0)
            self.assertIn(missing.encode(), os.pread(self.log.fileno(), 16384, 0))

    def test_selected_only(self):
        for roles, signo in ((ROLES, signal.SIGTERM), ((RECOVERY,), signal.SIGINT),
                             ((ROLES[0],), signal.SIGHUP), (ROLES[:2], signal.SIGQUIT)):
            proc = self.start(*roles, **GATES)
            children = self.ready(proc, roles)
            proc.send_signal(signo)
            self.finish(proc, 0, len(roles))
            self.assertCountEqual([int(pid) for pid, in self.events("term")], children.values())

    def test_unexpected_exit_stops_siblings_without_restart(self):
        for signo in (signal.SIGUSR1, signal.SIGUSR2, signal.SIGKILL):
            proc = self.start(*ROLES[:3])
            children = self.ready(proc, ROLES[:3])
            os.kill(children.pop(ROLES[1]), signo)
            self.finish(proc, 1, 3)
            self.assertCountEqual([int(pid) for pid, in self.events("term")], children.values())

    def test_partial_start_failure(self):
        self.finish(self.start(*ROLES[:3], FAIL_SECOND="1"), 1, 1)

    def test_pending_stop_before_first_fork(self):
        self.finish(self.start(*ROLES[:3], PENDING_STOP="1"), 0, 0)
        self.assertEqual(self.events("start"), [])

    def test_shared_kill_deadline(self):
        proc = self.start(*ROLES[:3], STUB_STUCK="1")
        self.ready(proc, ROLES[:3])
        before = time.monotonic()
        proc.terminate()
        self.finish(proc, 1, 3)
        self.assertGreaterEqual(time.monotonic() - before, 4.9)
        self.assertEqual(len(self.events("term")), 3)

    def test_supervisor_death(self):
        # Adopt and reap killed grandchildren even in a container with no init.
        prctl = ctypes.CDLL(None).prctl
        prior = ctypes.c_int()
        self.assertEqual(prctl(37, ctypes.byref(prior), 0, 0, 0), 0)  # GET_CHILD_SUBREAPER
        self.assertEqual(prctl(36, 1, 0, 0, 0), 0)  # SET_CHILD_SUBREAPER
        self.addCleanup(prctl, 36, prior.value, 0, 0, 0)
        proc = self.start(*ROLES[:2], STUB_STUCK="1")
        children = self.ready(proc, ROLES[:2])
        proc.kill()
        self.assertEqual(proc.wait(timeout=2), -signal.SIGKILL)
        deadline = time.monotonic() + 2
        for pid in children.values():
            while time.monotonic() < deadline:
                reaped, status = os.waitpid(pid, os.WNOHANG)
                if reaped:
                    self.assertEqual(os.waitstatus_to_exitcode(status), -signal.SIGKILL)
                    break
                time.sleep(0.01)
            else:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
                self.fail("resident survived supervisor death")


if __name__ == "__main__":
    unittest.main(verbosity=2)
