#!/usr/bin/env python3
"""Private PG18 and a local synthetic executable. No real downloader or feed."""
import argparse
from pathlib import Path
import select
import signal
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

GATE = "VIDEOROLL_C_ENABLE_DIRECT_SUBSCRIPTIONS"
FLAG = "VIDEOROLL_V2_SOURCE_SCANNER"
TTL = "YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS"
BIN = "VIDEOROLL_V2_YT_DLP"
CHANNEL = "UC0123456789012345678901"
URL = "https://www.youtube.com/"
PL = URL + "playlist?list="
RSS = URL + "feeds/videos.xml?"

PROVIDER = r'''#!/usr/bin/python3 -I
import json, os, pathlib, sys, time
root = pathlib.Path(__file__).parent
assert "DATABASE_URL" not in os.environ and "VIDEOROLL_V2_INTERNAL_TOKEN" not in os.environ
assert sys.argv[1:4] == ["--ignore-config", "--flat-playlist", "--dump-json"]
assert sys.argv[-2] == "--" and os.getpgrp() == os.getpid()
url = sys.argv[-1]
with (root / "calls").open("a") as log:
    print(url, file=log)
if url.endswith(("PLfail001", "PLhold001")):
    sys.exit(7)
if url.endswith("PLempty01") or "UC9876543210987654321098" in url:
    sys.exit(0)
if url.endswith("PLwait001"):
    (root / "child").write_text(str(os.getpid()))
    for _ in range(300):
        if (root / "release").exists():
            break
        time.sleep(.05)
    else:
        sys.exit(6)
video = url[-11:] if "PLack" in url else "Abc0123_xyz"
print(json.dumps({"id": video}))
if url.endswith("/shorts"):
    print(json.dumps({"id": "Shi0123_xyz"}))
'''


def exercise(f, c, minimal, wrapped):
    sql = f.sql
    assert sql("SHOW server_version_num").startswith("18")
    provider, calls = f.root / "flat", f.root / "calls"
    provider.write_text(PROVIDER)
    provider.chmod(0o700)
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root / "no-storage"), YOUTUBE_USER_AGENT="tick-fixture")
    env.update({FLAG: "true", GATE: "true", BIN: str(provider)})

    def run(binary=c, rc=0, count=0, **changes):
        command = [binary] if binary == wrapped else [binary, "source-tick"]
        p = subprocess.run(command, env={**env, **changes}, cwd=f.root, capture_output=True,
                           text=True, timeout=12)
        assert p.returncode == rc, (p.returncode, p.stdout, p.stderr)
        assert not any(x in p.stderr for x in (f.password, f.token, "secret-marker"))
        if not rc:
            assert p.stdout == f"source_scans_completed={count}\n", p.stdout
        elif rc == 1:
            assert not p.stdout and "held" in p.stderr, p.stderr

    def seed(*ids):
        calls.write_text("")
        rows = [f"(gen_random_uuid(),'{'channel' if sid.startswith('UC') else 'playlist'}','{sid}',"
                f"now()+interval '{index} seconds')" for index, sid in enumerate(ids)]
        sql("DELETE FROM youtube_sources; DELETE FROM app_settings; "
            "INSERT INTO youtube_sources(id,source_type,source_id,created_at) VALUES " + ",".join(rows))

    def check(sid, predicate):
        actual = sql(f"SELECT ({predicate}) FROM youtube_sources WHERE source_id='{sid}'")
        assert actual == "t", (sid, predicate, actual)

    seed("PLflat001", CHANNEL, "PLbusy001")
    sql("UPDATE youtube_sources SET scan_lock_owner='other',scan_lock_until=now()+interval '1 day' "
        "WHERE source_id='PLbusy001'; UPDATE youtube_sources SET scan_limit=1 WHERE source_type='channel'")
    run(minimal, 2)
    run(**{FLAG: "TRUE", GATE: "", BIN: "missing"})
    for change in ({GATE: "TRUE"}, {BIN: "flat"}, {BIN: str(f.root)}, {TTL: "+3601"}):
        run(rc=2, **change)
    for change in ({"HTTPS_PROXY": "secret-marker"}, {"YOUTUBE_COOKIE_FILE": "secret-marker"}):
        run(rc=1, **change)
    sql("""INSERT INTO app_settings(key,value_json) VALUES
        ('youtube.settings','{"cookies_txt_enc":"secret-marker","cookies_enabled":false}')""")
    run(rc=1)
    sql("""UPDATE app_settings SET value_json='{"proxy":"secret-marker"}'""")
    run(rc=1)
    sql("""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
    run()
    assert not calls.read_text() and sql("SELECT bool_and(last_scan_started_at IS NULL) FROM youtube_sources") == "t"
    sql("DELETE FROM app_settings")
    run(count=2)
    run()
    assert calls.read_text().splitlines() == [PL + "PLflat001", URL + f"channel/{CHANNEL}/videos",
                                             URL + f"channel/{CHANNEL}/shorts"]
    check(CHANNEL, "last_scan_discovered_count=2 AND last_scan_created_count=1 AND "
                   "last_scan_skipped_duplicates=1 AND last_scan_started_pipeline_count=1")
    check("PLbusy001", "last_scan_started_at IS NULL AND scan_lock_owner='other'")
    assert sql("SELECT count(*) FROM ingested_videos") == "2"
    assert sql("SELECT count(*) FROM operation_inbox WHERE operation_key='vr2:'||workflow_id||':download:1' "
               "AND stage='download' AND lease_owner IS NULL AND runtime_engine='rust-v2'") == "2"
    print("PASS gates, pause, pre-existing lease, ordered tabs, dedupe before limit, pending work", flush=True)

    channel = "UC9876543210987654321098"
    seed("PLfail001", "PLempty01", channel)
    run(wrapped, count=2)
    assert calls.read_text().splitlines() == [PL + "PLfail001", RSS + "playlist_id=PLfail001",
        PL + "PLempty01", RSS + "playlist_id=PLempty01", URL + f"channel/{channel}/videos",
        URL + f"channel/{channel}/shorts", RSS + f"channel_id={channel}"]
    check("PLfail001", "total_failed_scan_count=1 AND scan_lock_owner IS NULL")
    check("PLempty01", "total_failed_scan_count=0 AND last_scan_created_count=0 AND scan_lock_owner IS NULL")
    check(channel, "last_scan_created_count=1 AND scan_lock_owner IS NULL")
    seed("PLhold001", "PLnext001")
    run(wrapped, 1)
    check("PLhold001", "scan_lock_owner IS NOT NULL AND last_scan_finished_at IS NULL")
    check("PLnext001", "last_scan_started_at IS NULL")
    print("PASS RSS fallback only after empty tabs, known failure vs empty success, RSS hold", flush=True)

    # One flat tab: COMMIT claim, initial heartbeat, item, settlement.
    for drop in range(1, 5):
        sid = f"PLack{drop:06d}"
        seed(sid, "PLnext001")
        run(wrapped, 1, TEST_DROP_ACK=str(drop))
        check("PLnext001", "last_scan_started_at IS NULL")
        assert calls.read_text().splitlines() == ([] if drop < 3 else [PL + sid])
        if drop == 4:
            check(sid, "total_scan_count=1 AND scan_lock_owner IS NULL")
        else:
            check(sid, "total_scan_count=0 AND scan_lock_owner IS NOT NULL AND isfinite(scan_lock_until)")
        assert sql(f"SELECT count(*) FROM ingested_videos v JOIN operation_inbox i ON v.task_id=i.task_id "
                   f"WHERE v.source_id='{sid}' AND i.operation_key='vr2:'||i.workflow_id||':download:1'") == str(int(drop >= 3))
    print("PASS lost claim, renewal, item and settlement ACKs after real commits; no next claim", flush=True)

    child, release = f.root / "child", f.root / "release"
    for mode in ("stop", "lost", "settings", "pause"):
        seed("PLwait001", "PLnext001")
        child.unlink(missing_ok=True)
        release.unlink(missing_ok=True)
        with subprocess.Popen([c, "source-tick"], env={**env, TTL: "-1"}, cwd=f.root,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            try:
                deadline = time.monotonic() + 6
                while not (child.exists() and child.stat().st_size):
                    assert time.monotonic() < deadline and p.poll() is None
                    time.sleep(.02)
                pid = int(child.read_text())
                check("PLwait001", "scan_lock_until-last_scan_started_at BETWEEN interval '60 seconds' "
                                   "AND interval '65 seconds'")
                if mode == "stop":
                    p.send_signal(signal.SIGTERM)
                elif mode == "lost":
                    sql("UPDATE youtube_sources SET scan_lock_owner='other' WHERE source_id='PLwait001'")
                elif mode == "settings":
                    sql("""INSERT INTO app_settings(key,value_json) VALUES ('youtube.settings','{"proxy":"secret-marker"}')""")
                else:
                    sql("""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
                if mode != "stop":
                    release.touch()
                out, err = p.communicate(timeout=6)
                assert b"secret-marker" not in err
                if mode == "pause":
                    assert p.returncode == 0 and out == b"source_scans_completed=1\n", (out, err)
                else:
                    assert p.returncode == 1 and not out, (out, err)
                    check("PLwait001", "last_scan_finished_at IS NULL AND scan_lock_owner IS NOT NULL")
                assert not Path(f"/proc/{pid}").exists()
                check("PLnext001", "last_scan_started_at IS NULL")
                assert calls.read_text().splitlines() == [PL + "PLwait001"]
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait(timeout=3)
    print("PASS minimum TTL, SIGTERM child cleanup, owner and settings races, pause before next claim", flush=True)

    role = "youtube-subscription-worker"
    seed("PLack900001", "PLnext001")
    for binary, flags in ((minimal, {}), (c, {FLAG: "1"}), (c, {GATE: "TRUE"})):
        p = subprocess.run([binary, role], cwd=f.root, env={**env, **flags}, capture_output=True, timeout=6)
        assert p.returncode == 2 and not p.stdout
    p = subprocess.run([c, "worker-group", role], cwd=f.root, capture_output=True, timeout=6,
                       env={**env, "VIDEOROLL_C_ENABLE_WORKER_GROUP": "true"})
    assert p.returncode == 2 and not calls.read_text()
    p = subprocess.run([wrapped, "resident"], cwd=f.root, capture_output=True, timeout=6,
                       env={**env, "TEST_DROP_ACK": "4"})
    assert p.returncode == 1 and not p.stdout and b"held" in p.stderr
    check("PLack900001", "total_scan_count=1 AND scan_lock_owner IS NULL")
    check("PLnext001", "last_scan_started_at IS NULL")
    print("PASS resident gates, no automatic group selection, stop after lost settlement ACK", flush=True)

    def count_line(p, timeout):
        assert select.select([p.stdout], [], [], timeout)[0], "missing tick"
        return p.stdout.readline()

    # A long first pass distinguishes sleep-after-completion from a fixed grid.
    seed("PLwait001")
    release.unlink(missing_ok=True)
    child.unlink(missing_ok=True)
    start = time.monotonic()
    with subprocess.Popen([c, role], env={**env, "YOUTUBE_SOURCE_SCAN_TICK_SECONDS": "+1"},
                          cwd=f.root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0) as p:
        try:
            while not child.exists():
                assert p.poll() is None and time.monotonic() - start < 6
                time.sleep(.02)
            sql("INSERT INTO youtube_sources(id,source_type,source_id) VALUES (gen_random_uuid(),'playlist','PLnew0001')")
            time.sleep(2)
            release.touch()
            assert count_line(p, 5) == b"source_scans_completed=1\n"
            end = time.monotonic()
            check("PLnew0001", "last_scan_started_at IS NULL")
            assert count_line(p, 21) == b"source_scans_completed=1\n"
            assert 14.7 <= time.monotonic() - end < 21
            assert calls.read_text().splitlines() == [PL + "PLwait001", PL + "PLnew0001"]
            p.send_signal(signal.SIGINT)
            assert p.wait(timeout=3) == 0 and not p.stdout.read()
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=3)
    print("PASS immediate snapshot, actual 15s after completion, new due snapshot and idle SIGINT", flush=True)

    seed("PLflat002")
    sql("""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
    with subprocess.Popen([c, role], env=env, cwd=f.root, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, bufsize=0) as p:
        try:
            assert count_line(p, 6) == b"source_scans_completed=0\n" and not calls.read_text()
            end = time.monotonic()
            sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            assert count_line(p, 37) == b"source_scans_completed=1\n"
            assert 29.7 <= time.monotonic() - end < 37
            assert calls.read_text().splitlines() == [PL + "PLflat002"]
            p.terminate()
            assert p.wait(timeout=3) == 0 and not p.stdout.read()
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=3)
    print("PASS paused first pass, actual 30s default, resume and idle SIGTERM", flush=True)

    seed("PLflat001")
    sql(f"CREATE ROLE tick_reader LOGIN PASSWORD '{f.password}'; "
        "GRANT SELECT,UPDATE,INSERT ON ALL TABLES IN SCHEMA public TO tick_reader; "
        "ALTER TABLE youtube_sources ENABLE ROW LEVEL SECURITY")
    run(rc=1, DATABASE_URL=f.db.replace("//postgres:", "//tick_reader:"))
    sql("ALTER TABLE youtube_sources DISABLE ROW LEVEL SECURITY; DELETE FROM youtube_sources; "
        "INSERT INTO youtube_sources(id,source_type,source_id) "
        "SELECT gen_random_uuid(),'playlist','PLmass00'||i FROM generate_series(1,4097) i")
    run(rc=1)
    assert not calls.read_text() and not (f.root / "no-storage").exists()
    print("PASS hidden source rows and oversized snapshot held before execution", flush=True)


def main():
    parser = argparse.ArgumentParser()
    for name in ("c", "minimal", "wrapped"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-source-tick-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            exercise(f, args.c.resolve(), args.minimal.resolve(), args.wrapped.resolve())
        finally:
            f.close()


if __name__ == "__main__":
    main()
