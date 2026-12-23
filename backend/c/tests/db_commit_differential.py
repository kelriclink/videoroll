#!/usr/bin/env python3
"""Real isolated PG18 COMMIT vs command-ok ROLLBACK tag."""
import os
import pathlib
import subprocess
import source_recovery_differential as fixture
ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_DB_COMMIT_TEST",ROOT/"backend/c/.deps/cmake-debug/vr_db_commit_test"))
try:
    db=fixture.initialize()
    tag=subprocess.run(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-v","ON_ERROR_STOP=0",
                        "-c","BEGIN","-c","SELECT 1/0","-c","COMMIT"],text=True,capture_output=True,check=False)
    assert "ROLLBACK" in tag.stdout,(tag.stdout,tag.stderr)
    subprocess.run([str(C),db],check=True,timeout=15)
finally:
    if fixture.created:
        subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
