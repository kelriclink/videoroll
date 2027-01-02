#!/usr/bin/env python3
"""Run offline path/config/identity tests for all three dormant SAU operators.

Usage: python3 backend/c/tests/sau_process_paths.py
Requires a C compiler, ICU development headers, and the videoroll account/group.
Run as root or videoroll to verify relaxed directory ownership without mocking NSS.
As root, also executes each compiled fixture after dropping to videoroll:videoroll.
No database, service, network, browser, namespace privilege or real SAU is used.
"""
import grp
import os
from pathlib import Path
import pwd
import shlex
import subprocess
import tempfile


def main():
    backend = Path(__file__).resolve().parents[1]
    uid = pwd.getpwnam("videoroll").pw_uid
    gid = grp.getgrnam("videoroll").gr_gid
    if os.geteuid() not in (0, uid) or (os.geteuid() != 0 and os.getegid() != gid):
        raise SystemExit("Run as root or videoroll:videoroll for ownership tests")
    icu = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", "icu-uc"], text=True))
    with tempfile.TemporaryDirectory(prefix="vr-sau-paths-") as directory:
        base = Path(directory)
        if os.geteuid() == 0:
            os.chown(base, uid, gid)
        runtime, cookies = base / "custom runtime", base / "independent cookies"
        runtime.mkdir(mode=0o700)
        cookies.mkdir(mode=0o700)
        if os.geteuid() == 0:
            os.chown(runtime, uid, gid)
            os.chown(cookies, uid, gid)
        for source, kind in (("sau_process_draft.c", "UPLOAD"),
                             ("sau_login_process_draft.c", "LOGIN"),
                             ("sau_check_process_draft.c", "CHECK")):
            output = base / f"{kind}.output"
            executable = base / f"custom {kind} executable"
            executable.write_text("#!/bin/sh\nprintf '%s\\n' \"$HOME\" \"$PATH\" \"$SAU_COOKIES_DIR\" \"$@\" > " + shlex.quote(str(output)) + "\n")
            executable.chmod(0o700)
            if os.geteuid() == 0:
                os.chown(executable, uid, gid)
            binary = base / f"test-{kind}"
            command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c17", "-O0", "-g", "-UNDEBUG",
                       "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                       "-Werror=implicit-function-declaration", "-Werror=incompatible-pointer-types",
                       "-Wno-misleading-indentation", f"-DSAU_{kind}=1",
                       f'-DSAU_DRAFT_SOURCE="{backend / "src/services" / source}"',
                       "-I", str(backend / "include"), "-I", str(backend / "third_party/yyjson/src"),
                       str(backend / "tests/sau_process_paths.c"), str(backend / "src/app/config.c"),
                       str(backend / "src/app/error.c"), str(backend / "third_party/yyjson/src/yyjson.c"),
                       *icu, "-pthread", "-o", str(binary)]
            subprocess.run(command, check=True)
            if os.geteuid() == 0:
                os.chown(binary, uid, gid)
            arguments = [str(binary), str(runtime), str(cookies), str(executable), str(output)]
            subprocess.run(arguments, check=True)
            if os.geteuid() == 0:
                output.unlink()
                subprocess.run(arguments, user=uid, group=gid, extra_groups=[], check=True)
            print(f"{source}: PASS", flush=True)


if __name__ == "__main__":
    main()
