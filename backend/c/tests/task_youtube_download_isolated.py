"""Run the synchronous admission test only against a fresh migrated PG18."""
import os
from pathlib import Path
import subprocess
import sys

import source_recovery_differential as fixture


if __name__ == "__main__":
    try:
        env = dict(os.environ, DATABASE_URL=fixture.initialize(),
                   VIDEOROLL_C_TEST_POSTGRES=fixture.CONTAINER)
        subprocess.run([sys.executable, Path(__file__).with_name("task_youtube_download.py")],
                       env=env, check=True, timeout=180)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True)
