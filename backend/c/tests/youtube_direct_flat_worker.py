"""Only run the self-exec flat provider test inside a private network namespace."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--parent-netns", required=True)
    parser.add_argument("--build", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-flat-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(Path(tmp), env)
        try:
            fixture.init()
            binary = args.build.resolve() / "vr_youtube_direct_flat_worker_test"
            subprocess.run([binary], cwd=tmp, check=True, timeout=60,
                           env={**env, "VR_FLAT_FIXTURE_DB": fixture.db,
                                "YOUTUBE_USER_AGENT": "flat-fixture"})
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
