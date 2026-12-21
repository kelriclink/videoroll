#!/usr/bin/env python3
"""Exercise C remote YouTube admission against the disposable local PostgreSQL."""

import hashlib
import json
import os
import secrets
import socket
import subprocess
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.parse import urlparse


ROOT = Path(__file__).resolve().parents[3]
BINARY = Path(
    os.environ.get(
        "VIDEOROLL_C_TEST_BINARY",
        str(ROOT / "backend/c/.deps/cmake-build/videoroll-c"),
    )
).resolve()
DATABASE_URL = os.environ.get(
    "DATABASE_URL", "postgresql://postgres@127.0.0.1:55432/postgres"
)
parsed_db = urlparse(DATABASE_URL)
assert parsed_db.hostname in ("127.0.0.1", "localhost")
assert parsed_db.port == 55432 and parsed_db.path == "/postgres", (
    "this script only runs against the disposable local PostgreSQL container"
)
assert BINARY.is_file(), f"C binary not found: {BINARY}"


def sql(query):
    return subprocess.check_output(
        [
            "docker",
            "exec",
            "videoroll-worker-test",
            "psql",
            "-U",
            "postgres",
            "-Atq",
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            query,
        ],
        text=True,
    ).strip()


def call(base, method="POST", path="/remote/auto/youtube", body=None,
         token=None, key=None, admin=None):
    headers = {"Content-Type": "application/json"}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if key is not None:
        headers["Idempotency-Key"] = key
    if admin is not None:
        headers["x-videoroll-v2-internal-token"] = admin
    data = None if body is None else json.dumps(body).encode()
    request = urllib.request.Request(
        base + "/api/v1" + path, data=data, headers=headers, method=method
    )
    try:
        response = urllib.request.urlopen(request, timeout=15)
    except urllib.error.HTTPError as error:
        response = error
    raw = response.read()
    try:
        payload = json.loads(raw)
    except ValueError:
        payload = raw.decode(errors="replace")
    return response.status, payload


def source_url():
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-"
    identifier = "".join(secrets.choice(alphabet) for _ in range(11))
    return f"https://www.youtube.com/watch?v={identifier}", identifier


with socket.socket() as probe:
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
base = f"http://127.0.0.1:{port}"
admin_token = "c-remote-auto-test-" + secrets.token_urlsafe(28)
remote_token = secrets.token_urlsafe(32)
rotated_token = secrets.token_urlsafe(32)
storage_root = ROOT / ".videoroll-test-storage" / "remote-auto-youtube"
storage_root.mkdir(parents=True, exist_ok=True)
log_path = ROOT / ".videoroll-test-remote-auto-youtube.log"
environment = os.environ.copy()
environment.update(
    {
        "DATABASE_URL": DATABASE_URL,
        "VIDEOROLL_V2_INTERNAL_TOKEN": admin_token,
        "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}",
        "VIDEOROLL_V2_STORAGE_ROOT": str(storage_root),
        "ADMIN_BOOTSTRAP_SECRET": "c-remote-auto-youtube-test-bootstrap-secret",
    }
)

with log_path.open("w") as log_file:
    api = subprocess.Popen(
        [str(BINARY), "api"],
        cwd=ROOT,
        env=environment,
        stdout=log_file,
        stderr=subprocess.STDOUT,
    )
    try:
        for _ in range(100):
            if api.poll() is not None:
                raise RuntimeError(f"C API exited with status {api.returncode}")
            try:
                with urllib.request.urlopen(base + "/health", timeout=1) as health:
                    if health.status == 200:
                        break
            except (OSError, urllib.error.URLError):
                time.sleep(0.1)
        else:
            raise RuntimeError("C API did not become ready")

        status, old_route = call(base, method="GET")
        assert status == 410 and "Idempotency-Key" in old_route["detail"]

        status, config = call(
            base, method="PUT", path="/settings/api", body={"token": ""},
            admin=admin_token,
        )
        assert status == 200 and config["token_set"] is False, (status, config)
        url, video_id = source_url()
        body = {
            "url": url,
            "proof_url": "https://source.example.org/permission.txt",
            "ignored_legacy_field": "ignored",
        }
        assert call(base, body=body, token=remote_token, key="unconfigured")[0] == 403

        status, config = call(
            base, method="PUT", path="/settings/api", body={"token": remote_token},
            admin=admin_token,
        )
        assert status == 200 and config["token_set"] is True, (status, config)
        assert call(base, body=None, token="wrong-token", key="auth-first")[0] == 401
        assert call(base, body=body, token=remote_token)[0] == 400
        assert call(base, body={"url": "https://example.com/video"},
                    token=remote_token, key="bad-url")[0] == 400
        assert call(base, body={"url": url, "license": "bad"},
                    token=remote_token, key="bad-license")[0] == 400
        assert call(base, body={"url": url, "proof_url": "file:///etc/passwd"},
                    token=remote_token, key="bad-proof")[0] == 400
        large = b" " * (32 * 1024 + 1)
        large_request = urllib.request.Request(
            base + "/api/v1/remote/auto/youtube",
            data=large,
            headers={"Authorization": "Bearer wrong-token", "Idempotency-Key": "large"},
            method="POST",
        )
        try:
            response = urllib.request.urlopen(large_request, timeout=15)
        except urllib.error.HTTPError as error:
            response = error
        assert response.status == 401, response.status
        large_request = urllib.request.Request(
            base + "/api/v1/remote/auto/youtube",
            data=large,
            headers={"Authorization": "Bearer " + remote_token, "Idempotency-Key": "large"},
            method="POST",
        )
        try:
            response = urllib.request.urlopen(large_request, timeout=15)
        except urllib.error.HTTPError as error:
            response = error
        assert response.status == 413, response.status
        print("PASS: public GET 410, token settings, auth precedence, body/key/URL/license/proof validation")

        key = "c-remote-youtube-main"
        status, created = call(base, body=body, token=remote_token, key=key)
        assert status == 200 and created["deduped"] is False, (status, created)
        assert created["source_id"] == video_id and created["task_id"]
        assert created["pipeline_job_id"]
        expected_payload = {
            "url": url,
            "license": "authorized",
            "proof_url": body["proof_url"],
            "auto_publish": None,
        }
        expected_hash = hashlib.sha256(
            json.dumps(expected_payload, sort_keys=True, separators=(",", ":")).encode()
        ).hexdigest()
        token_hash = hashlib.sha256(remote_token.encode()).hexdigest()
        assert sql(
            "SELECT token_hash||'|'||request_hash||'|'||status||'|'||"
            "COALESCE(lease_owner,'') FROM remote_api_requests "
            f"WHERE token_hash='{token_hash}' AND idempotency_key='{key}'"
        ) == f"{token_hash}|{expected_hash}|completed|"
        assert sql(
            "SELECT runtime_owner||'|'||source_license::text||'|'||source_url||'|'||"
            "COALESCE(source_proof_url,'')||'|'||origin_kind||'|'||created_by "
            f"FROM tasks WHERE id='{created['task_id']}'"
        ) == f"rust|authorized|{url}|{body['proof_url']}|auto_youtube|auto_youtube"
        assert sql(
            "SELECT state||'|'||current_stage||'|'||configuration::text "
            f"FROM vr2_workflows WHERE id='{created['pipeline_job_id']}'"
        ) == "running|download|{\"legacy_auto_runtime_profile\": true}"
        assert sql(
            "SELECT stage||'|'||generation||'|'||max_attempts||'|'||runtime_engine "
            f"FROM operation_inbox WHERE workflow_id='{created['pipeline_job_id']}'"
        ) == "download|1|4|rust-v2"
        assert sql(
            "SELECT count(*) FROM workflow_events "
            f"WHERE workflow_id='{created['pipeline_job_id']}' AND kind='workflow.started'"
        ) == "1"
        status, replay = call(base, body=body, token=remote_token, key=key)
        assert status == 200 and replay == created, (status, replay, created)
        assert call(
            base, body={**body, "auto_publish": True}, token=remote_token, key=key
        )[0] == 409
        for saved_state in ("pending", "failed"):
            saved_key = "c-remote-youtube-existing-" + saved_state
            sql(
                "INSERT INTO remote_api_requests"
                "(id,token_hash,idempotency_key,request_hash,request_json,status,lease_owner,lease_until) "
                f"VALUES(gen_random_uuid(),'{token_hash}','{saved_key}','{expected_hash}',"
                f"'{{}}'::jsonb,'{saved_state}','remote-api',now()-interval '1 day')"
            )
            assert call(base, body=body, token=remote_token, key=saved_key)[0] == 409
            assert sql(
                "SELECT status FROM remote_api_requests "
                f"WHERE token_hash='{token_hash}' AND idempotency_key='{saved_key}'"
            ) == saved_state
        python_response = {
            "task_id": created["task_id"],
            "pipeline_job_id": None,
            "deduped": True,
            "source_id": "PyThOnReplay1",
        }
        sql(
            "INSERT INTO remote_api_requests"
            "(id,token_hash,idempotency_key,request_hash,request_json,status,response_json) "
            f"VALUES(gen_random_uuid(),'{token_hash}','c-python-created-replay','{expected_hash}',"
            f"'{{}}'::jsonb,'completed','{json.dumps(python_response)}'::jsonb)"
        )
        status, python_replay = call(
            base, body=body, token=remote_token, key="c-python-created-replay"
        )
        assert status == 200 and python_replay == python_response
        print("PASS: canonical hash, compatible Task/workflow/operation/event writes and idempotent replay")

        blank_proof_url, blank_proof_id = source_url()
        blank_proof = {"url": blank_proof_url, "proof_url": " " * 2050}
        status, blank_proof_response = call(
            base, body=blank_proof, token=remote_token, key="c-remote-youtube-blank-proof"
        )
        assert status == 200 and blank_proof_response["source_id"] == blank_proof_id
        blank_hash = hashlib.sha256(
            json.dumps(
                {
                    "url": blank_proof_url,
                    "license": "authorized",
                    "proof_url": " " * 2050,
                    "auto_publish": None,
                },
                sort_keys=True,
                separators=(",", ":"),
            ).encode()
        ).hexdigest()
        blank_token_hash = hashlib.sha256(remote_token.encode()).hexdigest()
        assert sql(
            "SELECT request_hash FROM remote_api_requests "
            f"WHERE token_hash='{blank_token_hash}' "
            "AND idempotency_key='c-remote-youtube-blank-proof'"
        ) == blank_hash
        assert sql(
            "SELECT COALESCE(source_proof_url,'NULL') FROM tasks "
            f"WHERE id='{blank_proof_response['task_id']}'"
        ) == "NULL"
        print("PASS: blank proof is omitted for dispatch but preserved in the original request hash")

        status, duplicate = call(
            base, body=body, token=remote_token, key="c-remote-youtube-different-key"
        )
        assert status == 200 and duplicate["deduped"] is True
        assert duplicate["task_id"] == created["task_id"]
        assert duplicate["pipeline_job_id"] is None
        print("PASS: cross-key YouTube source deduplication")

        concurrent_url, concurrent_id = source_url()
        concurrent_body = {"url": concurrent_url}
        with ThreadPoolExecutor(max_workers=4) as pool:
            replies = list(
                pool.map(
                    lambda _: call(
                        base, body=concurrent_body, token=remote_token,
                        key="c-remote-youtube-concurrent",
                    ),
                    range(4),
                )
            )
        assert all(code == 200 for code, _ in replies), replies
        assert len({value["task_id"] for _, value in replies}) == 1, replies
        assert replies[0][1]["source_id"] == concurrent_id
        print("PASS: concurrent identical requests settle once and replay the same Task")

        status, rotated = call(
            base, method="PUT", path="/settings/api", body={"token": rotated_token},
            admin=admin_token,
        )
        assert status == 200 and rotated["token_set"] is True
        assert call(base, body=body, token=remote_token, key="old-token")[0] == 401
        status, _ = call(base, body=body, token=rotated_token, key="new-token")
        assert status == 200
        rotated_hash = hashlib.sha256(rotated_token.encode()).hexdigest()
        quota_hash = hashlib.sha256(b"0" * 32).hexdigest()
        sql(
            "INSERT INTO remote_api_requests"
            "(id,token_hash,idempotency_key,request_hash,request_json,status) "
            "SELECT gen_random_uuid(),"
            f"'{rotated_hash}','c-remote-quota-'||n::text,'{quota_hash}',"
            "'{}'::jsonb,'completed' FROM generate_series(1,60) AS seq(n)"
        )
        assert call(base, body={"url": concurrent_url}, token=rotated_token,
                    key="burst-limit")[0] == 429
        status, disabled = call(
            base, method="PUT", path="/settings/api", body={"token": ""},
            admin=admin_token,
        )
        assert status == 200 and disabled["token_set"] is False
        assert call(base, body=body, token=rotated_token, key="revoked")[0] == 403
        print("PASS: token rotation/revocation and database-backed 60/minute quota")

    except Exception:
        log_file.flush()
        print(log_path.read_text(errors="replace"))
        raise
    finally:
        api.terminate()
        try:
            api.wait(timeout=5)
        except subprocess.TimeoutExpired:
            api.kill()
            api.wait(timeout=5)
        log_path.unlink(missing_ok=True)
