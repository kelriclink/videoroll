"""Cross-module isolation of C workdir, Bilibili and SAU HTTP worker callbacks."""
from concurrent.futures import ThreadPoolExecutor
from http.server import ThreadingHTTPServer
from pathlib import Path
import os
import subprocess
import tempfile
import threading
import time

import source_recovery_differential as f
import bilibili_settings_differential as b
import bilibili_auth_differential as a
import bilibili_read_async as bili
import workdir_maintenance_async as workdir
import social_accounts_differential as sau
import hashlib
import hmac


def main():
    db = f.initialize()
    server = ThreadingHTTPServer(("127.0.0.1", 0), bili.Mock)
    server.lock = threading.Lock()
    server.gate = None
    server.arrived = threading.Event()
    server.calls = 0
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    sidecar = sau.Sidecar()
    sidecar_worker = threading.Thread(target=sidecar.serve_forever, daemon=True)
    sidecar_worker.start()
    expected_token = "v1." + hmac.new(b.SECRET.encode(), b"videoroll-internal-service:v1",
                                     hashlib.sha256).hexdigest()
    gate = None
    try:
        with tempfile.TemporaryDirectory(prefix="vr-cross-async-") as directory:
            root = Path(directory)
            work = root / "work"
            marker = root / "marker"
            lib = root / "delay.so"
            (root / "delay.c").write_text(workdir.SOURCE)
            subprocess.run(["cc", "-shared", "-fPIC", "-o", str(lib),
                            str(root / "delay.c"), "-ldl"], check=True)
            owner = work / "youtube" / "stress"
            owner.mkdir(parents=True)
            payload = owner / "payload"
            payload.write_bytes(b"x")
            for i in range(300):
                os.link(payload, owner / f"slow-{i}")
            a.seed({"cookie_enc": "dbplain:v1:SESSDATA=synthetic-async"})
            before = a.state()
            env = {"VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK": "true",
                   "VIDEOROLL_V2_TEST_BILIBILI_BASE": f"http://127.0.0.1:{server.server_address[1]}",
                   "VIDEOROLL_V2_WORK_DIR": str(work), "WORKDIR_RECENT_GRACE_SECONDS": "0",
                   "LD_PRELOAD": str(lib), "VR_TEST_SCAN_MARKER": str(marker)}
            env["VIDEOROLL_V2_SOCIAL_PUBLISHER_URL"] = f"http://127.0.0.1:{sidecar.server_port}"
            instance = b.start(f.C, root, db, False, env)
            port = instance[2]
            try:
                gate = bili.hold(server)
                with ThreadPoolExecutor(max_workers=5) as pool:
                    upstream = pool.submit(b.req, port, path="/bilibili/auth/me", token=f.TOKEN)
                    assert server.arrived.wait(5)
                    scans = [pool.submit(workdir.get, port) for _ in range(2)]
                    sau.mode(sidecar, 200, sau.ROWS, delay=6)
                    social = pool.submit(sau.get, port)
                    sau.wait_calls(sidecar, 1)
                    peer = sau.abandoned(port)
                    try:
                        sau.wait_calls(sidecar, 2)
                        workdir.wait_marker(marker, 2)
                        assert not upstream.done() and all(not task.done() for task in scans)
                        bili.health(port, False, f.TOKEN)
                        assert workdir.get(port) == (503, {"detail": "workdir scanner busy"})
                        assert b.req(port, "/bilibili/archive/types", token=f.TOKEN)[0] == 503
                        assert server.calls == 1
                        assert sau.get(port) == (503, {"detail": "social account service busy"})
                        assert len(sau.calls(sidecar)) == 2 and not social.done()
                        peer.close()
                        sau.mode(sidecar, 200, [{"replacement": True}])
                        replacement = pool.submit(sau.retry_busy, port)
                        assert replacement.result(timeout=5) == (200, [{"replacement": True}])
                        assert not social.done() and not upstream.done()
                        bili.health(port, False, f.TOKEN)
                        assert sau.calls(sidecar) == [("/accounts", expected_token)] * 3
                    finally:
                        peer.close()
                        gate.set()
                    assert upstream.result(timeout=8) == (200, {"mid": 1, "uname": "mock",
                        "userid": None, "sign": None, "rank": None})
                    for scan in scans:
                        status, body = scan.result(timeout=12)
                        assert status == 200 and body["total_bytes"] == 301, (status, body)
                    assert social.result(timeout=10) == (200, sau.ROWS)
                    assert a.state() == before
                    print("PASS simultaneous 2 workdir, 1 Bili and 2 SAU jobs, health, independent saturation, cancellation/reuse and callback results", flush=True)
            finally:
                if gate:
                    gate.set()
                f.stop(instance)
    finally:
        if gate:
            gate.set()
        server.shutdown()
        server.server_close()
        worker.join(timeout=3)
        sidecar.shutdown()
        sidecar.server_close()
        sidecar_worker.join(timeout=3)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)
