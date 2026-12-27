#!/usr/bin/env python3
"""Run the quarantine fixture only against an explicitly created disposable PG."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import source_recovery_differential as fixture


def main():
    binary = Path(sys.argv[1]).resolve(strict=True)
    try:
        database = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-db-pool-quarantine-") as directory:
            subprocess.run([str(binary)], cwd=directory,
                           env={"PATH": os.environ["PATH"], "HOME": directory,
                                "VR_TEST_OWNED_DATABASE_URL": database},
                           check=True, timeout=30)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
