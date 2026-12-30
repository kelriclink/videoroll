"""Run actual C maintenance against a fake DB, then compare emitted SQL to Rust."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

C = Path(__file__).resolve().parents[1]
RUST = C.parents[1] / "rust/src/scheduler.rs"


def tokens(sql):
    # Ignore layout, preserving quoted literals, identifiers and operators.
    return re.findall(r"'(?:''|[^'])*'|\w+|->>|->|::|<=|>=|<>|\S", sql)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-ownership-lease-") as tmp:
        env = {"PATH": os.defpath, "TMPDIR": tmp, "LC_ALL": "C"}
        exe = Path(tmp) / "lease"
        subprocess.run([
            "cc", "-std=c11", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-I", C / "include", Path(__file__).with_suffix(".c"), C / "src/app/error.c",
            C / "src/services/worker_failure.c", "-o", exe,
        ], cwd=tmp, env=env, check=True, timeout=60)
        output = subprocess.run([exe], cwd=tmp, env=env, check=True, timeout=10,
                                text=True, stdout=subprocess.PIPE).stdout.splitlines()
    source = RUST.read_text(encoding="utf-8")
    names = ("requeue_expired_subtitles", "reclaim_paused_media_leases")
    if len(output) != len(names):
        raise AssertionError("expected exactly two C maintenance statements")
    for name, sql in zip(names, output):
        body = source.split(f"pub async fn {name}(", 1)[1].split("\n    }", 1)[0]
        expected = re.findall(r'"(WITH candidates AS .*?)"', body, re.S)
        if len(expected) != 1 or tokens(sql) != tokens(expected[0]):
            raise AssertionError(f"{name}: C statement differs from Rust or source format changed")
        print(f"PASS {name}: 10 transaction cases; C/Rust SQL tokens match")


if __name__ == "__main__":
    main()
