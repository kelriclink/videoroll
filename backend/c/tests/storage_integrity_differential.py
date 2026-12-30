#!/usr/bin/env python3
"""Sequential read-only CLI comparison. Run under unshare -n with the parent netns ID."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check, wire


def sha(data):
    return hashlib.sha256(data).hexdigest()


def seed(f, root):
    folder = root / "media"
    folder.mkdir()
    (folder / "subdir").mkdir()
    (folder / "subdir" / "deep").write_bytes(b"nested")
    for name in ["registered", "subtitle", "asset", "pending", "a,{}", 'q"uote', "视频",
                 "x.part", "x.partial", "bad\nname", "bad\\key", os.fsdecode(b"bad\xff")]:
        (folder / name).write_bytes(b"abc")
    os.mkfifo(folder / "pipe")
    (root.parent / "outside").mkdir()
    (root.parent / "outside" / "sentinel").write_bytes(b"synthetic outside")
    (root / "escape").symlink_to("../outside")
    (folder / "link").symlink_to("../../outside/sentinel")
    (root / "empty").touch()
    # A sparse file exceeds even the clamped 10 GiB ceiling; never read its contents.
    with (root / "above-cap").open("xb") as sparse:
        sparse.truncate(10240 * 1048576 + 1)
    block = b"x" * 1048576
    (root / "block").write_bytes(block)
    (root / "mismatch").write_bytes(b"abc")
    (root / "short").write_bytes(b"tiny")
    (root / "filtered").mkdir()
    for name in ("one.part", "two.partial"):
        (root / "filtered" / name).touch()
    task = "11111111-2222-3333-4444-555555555555"
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status)
        VALUES('{task}','local','own','created');
        INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES
          ('media/registered','{sha(b"abc")}',3,'live',now()),
          ('conflict',repeat('a',64),4,'live',now()),
          ('inactive','invalid',1,'deleting',now()),
          ('missing',NULL,42,'live',now());
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
          VALUES('media/registered','task','{task}','video_raw');
        INSERT INTO subtitles(id,task_id,format,storage_key)
          VALUES(gen_random_uuid(),'{task}','srt','media/subtitle');
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
          SELECT gen_random_uuid(),'{task}','video_raw',k,h,s FROM (VALUES
          ('../outside/sentinel',NULL,NULL), ('escape/sentinel',NULL,NULL),
          ('media/link',NULL,NULL), ('media/pipe',NULL,NULL), ('media/subdir',NULL,NULL),
          ('media/asset','',3), ('media/registered','{sha(b"abc").upper()}',3),
          ('above-cap',repeat('0',64),NULL),
          ('inactive','also invalid',2), ('conflict',repeat('b',64),4),
          ('sizes',NULL,1), ('sizes',NULL,2), ('bad-hash',repeat('g',64),1),
          ('negative',NULL,-1), ('mismatch',repeat('0',64),NULL), ('short',NULL,5),
          ('empty','{sha(b"")}',0), ('block','{sha(block)}',1048576),
          (repeat('k',1025),NULL,NULL), ('x//y',NULL,NULL), ('目录',NULL,NULL)
          ) AS v(k,h,s);
        INSERT INTO app_settings(key,value_json)
          VALUES('storage.pending_delete.fixture',jsonb_build_object('storage_key','media/pending'));
        CREATE ROLE audit_fixture LOGIN PASSWORD '{f.password}';
        ALTER ROLE audit_fixture SET default_transaction_read_only = on;
        GRANT SELECT ON assets,subtitles,storage_objects,storage_object_refs,app_settings TO audit_fixture;""")


def snapshot(f, root):
    tables = ("storage_objects", "storage_object_refs", "assets", "subtitles", "app_settings", "tasks")
    db = f.sql("SELECT md5(jsonb_build_array(" + ",".join(
        f"(SELECT jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)) FROM {table} t)" for table in tables
    ) + ")::text)")
    files = {}
    for child in [root, *root.rglob("*"), root.parent / "outside" / "sentinel"]:
        s = child.lstat()
        files[child] = (s.st_ino, s.st_mode, s.st_nlink, s.st_size, s.st_mtime_ns, s.st_ctime_ns,
                        sha(child.read_bytes()) if stat.S_ISREG(s.st_mode) and s.st_size <= 1048576 else None)
    return db, files


def compare(f, root, binaries):
    assert f.inspect() == f.container and (f.sock / ".s.PGSQL.5432").is_socket()
    env = dict(f.env, DATABASE_URL=f.db.replace("//postgres:", "//audit_fixture:"),
               VIDEOROLL_V2_STORAGE_ROOT=str(root), VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               TOKIO_WORKER_THREADS="2", RUST_LOG="off")
    trace = f.root / "connect.trace"
    pairs = 0

    def pair(*args, code=0):
        nonlocal pairs
        reports = []
        for binary in binaries:
            p = subprocess.run(["strace", "-f", "-qq", "-s", "256", "-e", "trace=connect",
                                "-o", trace, binary, "storage-integrity-audit", *args],
                               env=env, cwd=f.root, timeout=20, capture_output=True)
            assert p.returncode == code, (binary.name, args, p.returncode, p.stderr.replace(f.password.encode(), b"***")[:400])
            connects = trace.read_text()
            assert "AF_INET" not in connects, binary.name
            if code:
                assert not p.stdout
                continue
            assert str(f.sock / ".s.PGSQL.5432") in connects, binary.name
            reports.append(json.loads(p.stdout))
        pairs += 1
        if not code:
            assert wire(*reports), (args, [r["counts"] for r in reports])
            report = reports[0]
            assert report["read_only"] is True
            assert report["counts"] == Counter(row["status"] for row in report["entries"])
            return report

    before = snapshot(f, root)
    f.sql("ALTER TABLE storage_object_refs ENABLE ROW LEVEL SECURITY")
    p = subprocess.run([binaries[1], "storage-integrity-audit", "--directory=media"],
                       cwd=f.root, timeout=10, env=env, capture_output=True)
    assert p.returncode == 1 and not p.stdout  # cannot report candidates with hidden references
    f.sql("ALTER TABLE storage_object_refs DISABLE ROW LEVEL SECURITY")
    # C deliberately fails closed on configured symlinks, including ancestors.
    alias = f.root / "alias"
    alias.symlink_to(root)
    for path in (alias, alias / "media"):
        p = subprocess.run([binaries[1], "storage-integrity-audit"], cwd=f.root, timeout=10,
                           env=dict(env, VIDEOROLL_V2_STORAGE_ROOT=str(path)), capture_output=True)
        assert p.returncode == 1 and not p.stdout
    page = pair("--directory", "media")
    assert page["unregistered_candidates"] == ["media/a,{}", 'media/q"uote', "media/视频"]
    assert page["next_after"] is None and not page["directory_truncated"]
    assert page["hash_bytes_budget_used"] == 1048582
    assert page["counts"] == {"unsafe_path": 4, "not_regular_file": 3, "registry_not_live": 1,
                              "metadata_conflict": 2, "invalid_metadata": 2, "verified": 3,
                              "checksum_mismatch": 1, "size_mismatch": 1, "missing": 2,
                              "present_no_checksum": 2, "hash_deferred": 1}
    one = pair("--limit=0", "--directory=filtered")
    assert one["directory_truncated"] and not one["unregistered_candidates"]
    assert one["next_after"] == "../outside/sentinel"
    assert pair("--limit=-1")["entries"] == one["entries"]
    rest = pair("--after", one["next_after"])
    assert one["entries"] + rest["entries"] == page["entries"]
    assert not pair("--after=目录")["entries"]
    assert pair("--max-hash-mib=0")["counts"]["hash_deferred"] == 4
    full = pair("--max-hash-mib", "1")
    assert full["hash_bytes_budget_used"] == 1048576 and full["counts"]["hash_deferred"] == 3
    assert not pair("--directory=filtered", "--limit=2")["directory_truncated"]
    for bad in ("../outside", "escape", "media/link", "media/pipe", "absent", "media//subdir"):
        pair("--directory", bad, code=1)
    for opts in [("--limit",), ("--limit=2", "--limit=3"), ("--max-hash-mib=-1",),
                 ("--limit=9223372036854775808",), ("--max-hash-mib=18446744073709551616",), ("--write",)]:
        pair(*opts, code=2)
    assert before == snapshot(f, root)
    f.sql("""INSERT INTO assets(id,task_id,kind,storage_key)
        SELECT gen_random_uuid(),tasks.id,'video_raw','z/'||lpad(i::text,3,'0')
        FROM tasks CROSS JOIN generate_series(1,501) i""")
    before = snapshot(f, root)
    assert len(pair()["entries"]) == 100
    large = pair("--limit=999", "--max-hash-mib=18446744073709551615")
    assert large["counts"]["hash_deferred"] == 1 and large["hash_bytes_budget_used"] == 1048582
    assert len(large["entries"]) == 500 and large["next_after"] == large["entries"][-1]["key"]
    tail = pair("--after", large["next_after"])
    keys = [row["key"] for row in large["entries"] + tail["entries"]]
    assert tail["next_after"] is None and len(keys) == 501 + len(page["entries"])
    assert keys == sorted(set(keys)) and before == snapshot(f, root)
    print(f"storage-integrity-audit: {pairs} sequential Rust/C pairs passed; snapshots unchanged")


def main():
    if not __debug__:
        raise RuntimeError("requires assertions")
    parser = argparse.ArgumentParser()
    parser.add_argument("--parent-netns", required=True)
    parser.add_argument("--rust", type=Path, required=True)
    parser.add_argument("--c", type=Path, required=True)
    args = parser.parse_args()
    binaries = [args.rust.resolve(strict=True), args.c.resolve(strict=True)]
    assert binaries[0] != binaries[1]
    with tempfile.TemporaryDirectory(prefix="vr-audit-") as tmp:
        tmp = Path(tmp)
        env = {"PATH": PATH, "HOME": str(tmp)}
        namespace_check(env, args.parent_netns)
        f = Fixture(tmp, env)
        try:
            f.init()
            root = tmp / "storage"
            root.mkdir()
            seed(f, root)
            compare(f, root, binaries)
        finally:
            f.close()


if __name__ == "__main__":
    main()
