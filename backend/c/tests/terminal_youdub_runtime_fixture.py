"""Create a private YouDub ledger and cache tree for the real bridge."""
from contextlib import closing
from pathlib import Path
import sqlite3

BRIDGE = Path(__file__).resolve().parents[3] / "scripts/native/youdub_bridge.py"


def seed_runtime(root, native, job, status="succeeded"):
    session = root / "workfolder/local" / ("source__" + native)
    caches = [session, root / "workfolder/_uploads" / native]
    caches.extend(root / name / job for name in (
        ".videoroll-local-render", ".videoroll-local-render-layout-v2", ".videoroll-local-p1-mux-v1"))
    reclaimed = 0
    for cache in caches:
        cache.mkdir(parents=True)
        payload = cache / "fixture"
        payload.write_bytes(b"native cache")
        reclaimed += payload.stat().st_blocks * 512
    neighbor = session.parent / "source__neighbor"
    neighbor.mkdir()
    (neighbor / "fixture").write_bytes(b"keep")
    ledger = root / "data/youdub.sqlite"
    ledger.parent.mkdir()
    with closing(sqlite3.connect(ledger)) as conn, conn:
        conn.execute("CREATE TABLE tasks (id TEXT PRIMARY KEY, status TEXT, session_path TEXT)")
        conn.execute("INSERT INTO tasks VALUES (?,?,?)", (native, status, str(session)))
    return caches, ledger, neighbor / "fixture", reclaimed
