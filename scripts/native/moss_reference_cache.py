"""Private bounded persistent reference tokens. No pickle or raw voice files."""
from __future__ import annotations
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import time

def model_identity(model, codec):
    # Immutable installed checkpoint identity, including all executable/config
    # content and shard stat signatures. Separate schema/precision namespaces.
    entries = []
    for directory in (Path(model), Path(codec)):
        for p in sorted(directory.iterdir()):
            if not p.is_file():
                continue
            if p.suffix in (".json", ".py", ".jinja"):
                entries.append((directory.name, p.name, hashlib.sha256(p.read_bytes()).hexdigest()))
            elif p.suffix == ".safetensors":
                st = p.stat()
                entries.append((directory.name, p.name, st.st_size, st.st_mtime_ns, st.st_ino, st.st_dev))
    return hashlib.sha256(json.dumps(["reference-v1-fp32", entries]).encode()).hexdigest()

class ReferenceStore:
    def __init__(self, root, identity, limit=128*1024*1024):
        self.root = Path(root)
        self.identity = identity
        self.limit = limit
        self.path = self.root/"tokens.sqlite"
        try:
            self.root.mkdir(mode=0o700, parents=True, exist_ok=True)
            os.chmod(self.root, 0o700)
            with self._connect() as db:
                db.execute("CREATE TABLE IF NOT EXISTS tokens (identity TEXT,digest TEXT,frames INTEGER,channels INTEGER,blob BLOB,used INTEGER,PRIMARY KEY(identity,digest))")
        except (OSError, sqlite3.Error):
            self.path = None

    @contextmanager
    def _connect(self):
        db = sqlite3.connect(self.path, timeout=2)
        try:
            db.execute("PRAGMA busy_timeout=2000")
            pages = max(256, int(self.limit * 1.35 / db.execute("PRAGMA page_size").fetchone()[0]))
            db.execute(f"PRAGMA max_page_count={pages}")
            with db:
                yield db
        finally:
            db.close()

    def get(self, digest):
        if self.path is None:
            return None
        try:
            import numpy as np
            import torch
            with self._connect() as db:
                row = db.execute("SELECT frames,channels,blob FROM tokens WHERE identity=? AND digest=?", (self.identity,digest)).fetchone()
                if not row:
                    return None
                n,c,blob=row
                if not (0<n<=12000 and 0<c<=64 and len(blob)==n*c*4):
                    return None
                values=np.frombuffer(blob,dtype="<i4").copy().reshape(n,c)
                if (values<0).any() or (values>65535).any():
                    return None
                db.execute("UPDATE tokens SET used=? WHERE identity=? AND digest=?", (int(time.time()),self.identity,digest))
                return torch.from_numpy(values).long()
        except (OSError, ValueError, sqlite3.Error):
            return None

    def put_many(self, rows):
        if self.path is None:
            return
        try:
            values=[]
            for digest, codes in rows:
                a=codes.detach().cpu().numpy()
                if a.ndim!=2 or not (0<a.shape[0]<=12000 and 0<a.shape[1]<=64) or (a<0).any() or (a>65535).any():
                    continue
                blob=a.astype("<i4").tobytes()
                values.append((self.identity,digest,*a.shape,blob,int(time.time())))
            with self._connect() as db:
                db.executemany("INSERT OR REPLACE INTO tokens VALUES(?,?,?,?,?,?)",values)
                db.execute("DELETE FROM tokens WHERE used<?",(int(time.time())-30*86400,))
                size=db.execute("SELECT COALESCE(sum(length(blob)),0) FROM tokens").fetchone()[0]
                if size>self.limit:
                    for rowid,n in db.execute("SELECT rowid,length(blob) FROM tokens ORDER BY used,rowid").fetchall():
                        db.execute("DELETE FROM tokens WHERE rowid=?",(rowid,))
                        size-=n
                        if size<=self.limit*0.85:break
        except (OSError, ValueError, sqlite3.Error):
            pass
