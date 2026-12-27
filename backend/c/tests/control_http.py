"""Rust/C authenticated queue control and cleanup progress on private PG."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from unittest.mock import patch
import json
import subprocess
import tempfile
import time
from datetime import datetime
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import source_recovery_differential as f
from subtitle_dictionary_differential import API
from bilibili_p2_admission_differential import init

PAUSE = "/api/v1/subtitle/task_queue/pause"
PROGRESS = "/api/v1/maintenance/storage/cleanup-terminal"


def request(port, path, body=None, auth=True, method=None):
    req = Request(f"http://127.0.0.1:{port}" + path, method=method or ("GET" if body is None else "PUT"),
                  data=body, headers={"Content-Type": "application/json", **(API if auth else {})})
    try:
        res = urlopen(req, timeout=10)
    except HTTPError as err:
        res = err
    with res:
        data = res.read()
        mime = res.headers.get_content_type()
        return res.status, mime, json.loads(data) if mime == "application/json" else None


def header_only(port, path, method, auth=True):
    req = Request(f"http://127.0.0.1:{port}" + path, method=method, headers=API if auth else {})
    try:
        res = urlopen(req, timeout=10)
    except HTTPError as err:
        res = err
    with res:
        assert res.read() == b"", (path, method)
        return res.status, set((res.headers.get("Allow") or "").split(","))


def exercise(port):
    f.sql("DELETE FROM app_settings WHERE key IN ('workflow.global_pause','orchestrator.storage_resource_cleanup')")
    results = []
    for path, methods in [(PROGRESS, {"GET", "HEAD", "POST"}),
                          ("/api/v1/system/overview", {"GET", "HEAD"}),
                          ("/api/v1/render-management/local-device-profiles", {"GET", "HEAD", "PUT"})]:
        assert header_only(port,path,"HEAD",False)[0] == 401
        if path != "/api/v1/system/overview":
            assert header_only(port,path,"HEAD")[0] == 200
        for auth in (True, False):
            assert header_only(port,path,"DELETE",auth) == (405,methods)
    assert request(port,PAUSE,method="GET",auth=False)[0] == 401
    assert request(port,PAUSE,method="GET")[0] == 404
    for body, expected in [(b'{', 400), (b'{}', 422), (b'{"paused":1}', 422),
                           (b'{"paused":true,"extra":1}', 422), (b'{"paused":true,"paused":false}', 422),
                           (b'{"paused":true}', 200), (b'[true]', 200), (b'{"paused":false}', 200)]:
        result = request(port, PAUSE, body)
        assert result[0] == expected, (body, result)
        state = f.sql("SELECT version,value_json FROM app_settings WHERE key='workflow.global_pause'")
        if expected != 200:
            assert not state
        else:
            assert state.startswith("2|" if b"false" in body else "1|"), state
        results.append((result, state))
    assert request(port, PAUSE, b'{"paused":true}', False)[0] == 401
    assert request(port, PROGRESS, auth=False)[0] == 401
    for path in (PROGRESS, "/api/v1/maintenance/workdir/cleanup"):
        disabled = request(port, path, b"{}", method="POST")
        assert disabled[0] == 409, disabled
        results.append(disabled)
    results.append(request(port, PROGRESS))
    assert results[-1][2] == {"phase": "idle", "active": False}, results
    for owner, until, active in [("a","2099-01-01T00:00:00Z",True), ("b","2099-01-01T00:00:00Z",False),
                                 ("a","2000-01-01T00:00:00Z",False), ("a","2099-02-30T00:00:00Z",False)]:
        value = dict(manual_progress=dict(owner="a",phase="shared",scanned_tasks=9), lock_owner=owner,lock_until=until)
        f.sql("INSERT INTO app_settings(key,value_json) VALUES('orchestrator.storage_resource_cleanup',"
              + f.literal(json.dumps(value)) + ") ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
        result = request(port, PROGRESS)
        assert result[2] == dict(phase="shared", scanned_tasks=9, active=active), result
        results.append(result)
    # Rust distinguishes integer and floating-point Number variants; jsonb
    # equality alone would incorrectly report the malformed lease as active.
    for progress_owner, lock_owner, active in [(1, 1.0, False), (None, None, True), (True, True, True)]:
        value = dict(manual_progress=dict(owner=progress_owner, phase="shared"),
                     lock_owner=lock_owner, lock_until="2099-01-01T00:00:00Z")
        f.sql("UPDATE app_settings SET value_json=" + f.literal(json.dumps(value))
              + " WHERE key='orchestrator.storage_resource_cleanup'")
        result = request(port, PROGRESS)
        assert result[2] == dict(phase="shared", active=active), result
        results.append(result)
    path = "/api/v1/render-management/local-device-profiles"
    f.sql("DELETE FROM app_settings WHERE key='render.local_devices'")
    result = request(port, path)
    assert result[0] == 200 and result[2]["version"] == 0 and not result[2]["configured"], result
    results.append(result)
    profiles = result[2]["profiles"]
    data = dict(profiles=profiles, expected_version=0)
    profiles["intel"]["slots"] = 0
    result = request(port, path, json.dumps(data).encode())
    assert result[0] == 400, result
    results.append(result)
    profiles["intel"]["slots"] = 3
    with ThreadPoolExecutor(2) as pool:
        replies = sorted(pool.map(lambda _: request(port, path, json.dumps(data).encode()), range(2)))
    assert [r[0] for r in replies] == [200,409], replies
    assert request(port,path) == replies[0], replies
    assert replies[0][2]["version"] == 1 and replies[0][2]["node_capacity"] == 6
    results.extend(replies)
    # Serde-derived PolicyUpdate and nested DeviceProfile/LocalDeviceProfiles
    # sequences have exact declaration order; only final bit_depth defaults.
    device_fields=("enabled","slots","codec","quality","preset","rate_control","bitrate_kbps","bit_depth")
    values=replies[0][2]["profiles"]
    intel=[values["intel"][key] for key in device_fields[:-1]]
    nvidia=[values["nvidia"][key] for key in device_fields]
    positional=[intel,nvidia,values["allow_device_codec"],values["software_fallback"],
                values["nvidia_uuid"],values["nvidia_min_free_mib"]]
    accepted=request(port,path,json.dumps([1,positional]).encode())
    assert accepted[0]==200 and accepted[2]["version"]==2 and accepted[2]["profiles"]==values,accepted
    results.append(accepted)
    bad=request(port,path,json.dumps([2,[intel[:-1],*positional[1:]]]).encode())
    assert bad[0]==422 and request(port,path)==accepted,bad
    results.append(bad)
    # Stored serde_json::Value list representation is also accepted by Rust.
    f.sql("UPDATE app_settings SET value_json="+f.literal(json.dumps(positional))+",version=3 WHERE key='render.local_devices'")
    stored=request(port,path)
    assert stored[0]==200 and stored[2]["version"]==3 and stored[2]["profiles"]==values,stored
    results.append(stored)
    overview = "/api/v1/system/overview"
    assert request(port,overview,auth=False)[0] == 401
    result = request(port,overview)
    assert result[0] == 200 and result[2]["paused"] is False, result
    assert result[2]["capacities"]["render"] == 6 and "download_limit" not in result[2]
    assert header_only(port,overview,"HEAD")[0] == 200
    results.append(result)
    assert request(port,PAUSE,b'{"paused":true}')[0] == 200
    assert request(port,overview) == result
    time.sleep(3.1)
    refreshed = request(port,overview)
    assert refreshed[2]["paused"] is True
    assert refreshed[2]["local_render"]["accepting"] in (None, False)
    assert datetime.fromisoformat(refreshed[2].pop("sampled_at")) > datetime.fromisoformat(result[2].pop("sampled_at"))
    assert result[2]["counts"]["attention"] >= 1
    results.append(refreshed)
    return results


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        db = init(root)
        f.sql("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,publish_meta_json) "
              "VALUES(gen_random_uuid(),'local','own','failed','rust','{}')")
        results = []
        for binary in (f.RUST, f.C):
            env = dict(f.env_for(root,db), VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="true",
                       VIDEOROLL_V2_RENDER_SLOTS="9")
            with patch.object(f,"env_for",return_value=env):
                instance = f.start(binary, root, db)
            try:
                results.append(exercise(instance[2]))
                print("PASS", binary.name, flush=True)
            finally:
                f.stop(instance)
        assert results[0] == results[1], [(a,b) for a,b in zip(*results) if a != b]
        print("PASS Rust/C responses, versions, auth, leases, render CAS and dashboard cache")


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
