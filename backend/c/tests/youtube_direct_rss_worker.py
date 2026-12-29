#!/usr/bin/env python3
"""Run direct RSS continuation against disposable, Unix-socket-only PG18."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-net", required=True)
    parser.add_argument("--fixture", required=True, type=Path)
    args = parser.parse_args()
    binary = args.fixture.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-direct-rss-") as path:
        root = Path(path)
        env = {"PATH": PATH, "LC_ALL": "C", "HOME": path,
               "YOUTUBE_USER_AGENT": "vr-rss-fixture"}
        namespace_check(env, args.parent_net)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            assert fixture.db and fixture.sql("SELECT inet_server_addr() IS NULL") == "t"
            subprocess.run([binary], env={**env, "VR_RSS_FIXTURE_DB": fixture.db},
                           check=True, timeout=60, cwd=root)
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
