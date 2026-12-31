#!/usr/bin/env python3
"""Real C request paths against PG18, with targeted loss of successful COMMIT replies."""
import hashlib
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
import re
import socket
from socketserver import BaseRequestHandler, ThreadingTCPServer
import struct
import subprocess
import tempfile
from threading import Thread
from urllib.error import HTTPError
from urllib.parse import urlsplit, urlunsplit
from urllib.request import Request, urlopen
from uuid import uuid4

import downloaded_metadata_differential as metadata
from downloaded_cover_differential import HOST, Proxy, png
import download_ordinary_run_differential as ordinary
import source_recovery_differential as f


class DroppedCommit(BaseRequestHandler):
    def handle(self):
        # SSL and GSS are disabled on this loopback-only test connection.
        with socket.create_connection(self.server.upstream) as upstream:
            def requests():
                try:
                    while chunk := self.request.recv(65536):
                        upstream.sendall(chunk)
                except OSError:
                    pass
                finally:
                    try:
                        upstream.shutdown(socket.SHUT_WR)
                    except OSError:
                        pass

            peer = Thread(target=requests, daemon=True)
            peer.start()
            marked = False
            try:
                with upstream.makefile("rb") as response:
                    while header := response.read(5):
                        length, = struct.unpack("!I", header[1:])
                        payload = response.read(length - 4)
                        if header[:1] == b"N" and b"artifact-test-drop-confirmation" in payload:
                            marked = True
                            continue
                        if marked and header[:1] == b"C" and payload == b"COMMIT\0":
                            # PostgreSQL has already executed the real COMMIT.
                            # Deliver neither CommandComplete nor ReadyForQuery.
                            self.server.dropped.append(True)
                            break
                        self.request.sendall(header + payload)
            except OSError:
                pass
            finally:
                try:
                    self.request.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                peer.join(5)


class PGProxy(ThreadingTCPServer):
    daemon_threads = True

    def __init__(self, db):
        self.dropped = []
        url = urlsplit(db)
        self.upstream = (url.hostname, url.port)
        super().__init__(("127.0.0.1", 0), DroppedCommit)
        self.db = urlunsplit(url._replace(netloc=f"{url.username}:{url.password}@127.0.0.1:{self.server_address[1]}",
                                          query="sslmode=disable&gssencmode=disable"))


def install_faults():
    f.sql("""
        CREATE TABLE artifact_test_fault(task_id uuid PRIMARY KEY, kind text, outcome text);
        CREATE FUNCTION artifact_test_fault_hook() RETURNS trigger LANGUAGE plpgsql AS $$
        DECLARE fault text;
        BEGIN
          SELECT outcome INTO fault FROM artifact_test_fault
            WHERE task_id=NEW.task_id AND kind=NEW.kind::text;
          IF fault='reject' THEN
            RAISE EXCEPTION USING ERRCODE='23514', MESSAGE='artifact-test-confirmed-abort';
          ELSIF fault='drop' THEN
            RAISE NOTICE 'artifact-test-drop-confirmation';
          END IF;
          RETURN NEW;
        END $$;
        CREATE CONSTRAINT TRIGGER artifact_test_fault AFTER INSERT ON assets
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION artifact_test_fault_hook();
    """)


def http(port, route, body=b"", headers=None):
    req = Request(f"http://127.0.0.1:{port}{route}", data=body, method="POST",
                  headers={"x-videoroll-v2-internal-token": f.TOKEN, **(headers or {})})
    try:
        reply = urlopen(req, timeout=30)
    except HTTPError as exc:
        reply = exc
    with reply:
        return reply.status, json.load(reply)


def upload(port, task, kind, filename, data):
    boundary = uuid4().hex
    wire = (f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            'Content-Type: application/octet-stream\r\n\r\n').encode() + data + f"\r\n--{boundary}--\r\n".encode()
    return http(port, f"/api/v1/tasks/{task}/upload/{kind}", wire,
                {"Content-Type": f"multipart/form-data; boundary={boundary}"})


def check(root, route, task, kind, folder, pattern, outcome, log):
    disk = list((root / folder).glob(pattern))
    identity = re.findall(r"artifact COMMIT unconfirmed: asset_id=([0-9a-f-]{36}) storage_key=([^;\s]+);", log)
    if outcome == "drop":
        assert len(disk) == 1 and len(identity) == 1, (disk, log)
        asset_id, key = identity[0]
        assert root / key == disk[0], (route, key, disk, log)
        data = disk[0].read_bytes()
        sha = hashlib.sha256(data).hexdigest()
        # Reconciliation starts with the stable attempted id, then verifies the
        # asset, its storage object and reference against the retained bytes.
        assert f.sql(f"""SELECT count(*) FROM assets a JOIN storage_objects o USING (storage_key)
             JOIN storage_object_refs r USING (storage_key)
             WHERE a.task_id='{task}' AND a.kind='{kind}' AND a.id='{asset_id}'
             AND a.storage_key={f.literal(key)} AND a.sha256='{sha}' AND a.size_bytes={len(data)}
             AND o.checksum_sha256=a.sha256 AND o.size_bytes=a.size_bytes AND o.state='live'
             AND r.owner_id=a.task_id AND r.owner_type='task' AND r.role=a.kind::text""") == "1"
        print(f"PASS {route}: COMMIT reply lost; asset, reference and bytes reconcile by asset UUID", flush=True)
    else:
        assert not disk and not identity, (disk, log)
        assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='{kind}'") == "0"
        assert f.sql(f"SELECT count(*) FROM storage_objects WHERE storage_key LIKE {f.literal(folder + '/%')}") == "0"
        print(f"PASS {route}: confirmed COMMIT rejection; final file and DB rows absent", flush=True)


def main():
    thumbnail = ThreadingHTTPServer(("127.0.0.1", 0), Proxy)
    Thread(target=thumbnail.serve_forever, daemon=True).start()
    try:
        db = f.initialize()
        install_faults()
        settings = json.dumps({"cookies_enabled": False, "parallel_download_enabled": False,
                               "proxy": f"http://127.0.0.1:{thumbnail.server_port}"})
        f.sql(f"INSERT INTO app_settings(key,value_json) VALUES('youtube.settings',{f.literal(settings)})")
        with tempfile.TemporaryDirectory(prefix="vr-artifact-commit-") as tmp, PGProxy(db) as pg:
            Thread(target=pg.serve_forever, daemon=True).start()
            root = Path(tmp)
            sample = root / "sample.mp4"
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "color=s=160x90:d=1",
                            "-threads", "1", "-c:v", "libx264", "-pix_fmt", "yuv420p", str(sample)], check=True)
            video = sample.read_bytes()
            fake = root / "fake.py"
            fake.write_text(ordinary.FAKE)
            fake.chmod(0o700)
            info = {"id": "0123456789A", "title": "Commit fixture", "thumbnail": HOST + "/blue"}
            (root / "info.json").write_text(json.dumps(info))
            api_env = {"VIDEOROLL_V2_YT_DLP": str(fake), "MODE": "sidecar",
                       "CALLS": str(root / "api.calls"), "INFO": str(root / "info.json")}
            api = f.start(f.C, root, pg.db, extra_env=api_env)
            log = root / (f.C.name + ".log")
            try:
                for outcome in ("reject", "drop"):
                    for route, kind, prefix, pattern in (
                        ("video", "video_raw", "v2/artifacts", "*"),
                        ("cover", "cover_image", "v2/artifacts", "*"),
                        ("metadata", "metadata_json", "v2/youtube-meta", "*"),
                        ("ordinary", "cover_image", "final", "cover_youtube_*.jpg"),
                        ("recovery", "cover_image", "final", "cover_youtube_*.jpg"),
                    ):
                        offset = log.stat().st_size
                        dropped = len(pg.dropped)
                        if route == "ordinary":
                            (task, flow, job), env = ordinary.setup(root, pg.db, sample, "sidecar")
                            command = "download-ordinary-run"
                        elif route == "recovery":
                            entry = metadata.setup(root, pg.db, api[2], sample, sample,
                                                   hashlib.sha256(video).hexdigest(), route, info, "fail")
                            task, flow, job, env = entry["case"]["task"], entry["flow"], entry["job"], entry["env"]
                            command = "download-recovery-run"
                        else:
                            task = str(uuid4())
                            source = "youtube" if route == "metadata" else "local"
                            f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) "
                                  f"VALUES('{task}','{source}','https://youtu.be/0123456789A','own','created','rust')")
                        f.sql(f"INSERT INTO artifact_test_fault VALUES('{task}','{kind}','{outcome}')")
                        if route in ("ordinary", "recovery"):
                            result = subprocess.run([str(f.C), command, task, flow], env=env,
                                                    capture_output=True, text=True, timeout=40)
                            assert result.returncode == 1, result
                            state = f.sql(f"SELECT state FROM vr2_jobs WHERE id='{job}'")
                            assert state == ("succeeded" if outcome == "drop" else "running"), (route, state)
                            if outcome == "reject":
                                # Rejected jobs retain their existing lease for recovery;
                                # expire the fixture lease before admitting the next case.
                                f.sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}'")
                            diagnostics = result.stderr
                        else:
                            if route == "metadata":
                                result = http(api[2], f"/api/v1/tasks/{task}/actions/youtube_meta")
                            else:
                                filename, body = ("video.mp4", video) if route == "video" else ("cover.png", png((0, 0, 255)))
                                result = upload(api[2], task, route, filename, body)
                            assert result[0] == 500, (route, result)
                            diagnostics = log.read_bytes()[offset:].decode(errors="replace")
                        assert len(pg.dropped) - dropped == (outcome == "drop"), (route, outcome, diagnostics)
                        check(root, route, task, kind, f"{prefix}/{task}", pattern, outcome, diagnostics)
            finally:
                f.stop(api)
                pg.shutdown()
    finally:
        thumbnail.shutdown()
        thumbnail.server_close()
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
