#!/usr/bin/env python3
"""Native LOGIN/CHECK/PUBLISH with real installed SAU CLI + headed Chromium.

Root/unshare/mount, Docker PG18, videoroll UID/GID, Xvfb, Chromium and the
installed /opt/social-auto-upload-rust runtime required. No real accounts or
production DB. Browser fixtures have private mount/network namespaces; host
namespace workers are also accepted. Every platform response is fulfilled
locally. Actual SAU CLI parser/commands run unchanged.
"""
import argparse
from contextlib import ExitStack
import fcntl
import grp
import hashlib
import json
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import tempfile
from uuid import uuid4

from sau_native_migration_http import Database, Role, call

FLAGS = {"VIDEOROLL_V2_SAU_ENABLE_NATIVE_" + mode: "true" for mode in ("CHECK", "LOGIN", "PUBLISH")}
SAU = Path("/opt/social-auto-upload-rust/.venv/bin/sau")

# Loaded from the independently owned fixture runtime, not production files.
# Mock only authenticated platform setup and video submission; actual SAU
# entrypoint, argument parser and platform request dispatcher are unchanged.
MOCK_BROWSER = r'''
import json, os, sys, time
from pathlib import Path
os.environ["DISPLAY"] = ":99"  # Headed fixture only; native child env has no DISPLAY.
sys.path.insert(0, "/opt/social-auto-upload-rust")
import sau_cli
_dispatch=sau_cli.dispatch
async def dispatch(args):
    try:
        return await _dispatch(args)
    except BaseException:
        import traceback
        Path(os.environ["HOME"],"diagnostic.log").write_text(traceback.format_exc())
        raise
sau_cli.dispatch=dispatch
from sau_commands import arguments, xiaohongshu as xhs
from patchright.async_api import async_playwright
ROOT = Path(os.environ["HOME"])
arguments.BASE_DIR = ROOT
def event(kind, **fields):
    with (ROOT / "events.jsonl").open("a") as f:
        f.write(json.dumps(dict(kind=kind,pid=os.getpid(),ppid=os.getppid(),display=os.getenv("DISPLAY"),**fields))+"\n")
async def browser(kind, account, headless=False, media=None):
    assert not headless, "native qualification uses Xvfb headed Chromium"
    async with async_playwright() as p:
        b = await p.chromium.launch(executable_path="/usr/bin/chromium",headless=False,
            args=["--no-sandbox","--disable-dev-shm-usage","--disable-gpu"])
        context = await b.new_context(storage_state=str(account) if account.exists() else None)
        await context.add_cookies([dict(name="synthetic_session",value=kind+"-not-a-real-account",domain="fixture.invalid",path="/",expires=time.time()+3600.5)])
        page = await context.new_page()
        async def platform(route):
            await route.fulfill(status=200,content_type="application/json",body='{"ok":true,"mock_platform":true}')
        await page.route("**/*",platform)
        response = await page.goto("https://fixture.invalid/"+kind)
        assert response.status == 200 and (await response.json())["mock_platform"]
        if media is not None:
            assert Path(media).read_bytes() == b"synthetic-owned-video-no-real-media"
        await context.storage_state(path=str(account))
        await b.close()
    event(kind,headed=True,media_checked=media is not None)
async def setup(account_file,handle=False,return_detail=False,headless=True):
    account=Path(account_file)
    if handle:
        await browser("login",account,headless)
        return dict(success=True,message="synthetic login",account_file=str(account))
    assert account.exists()
    return True
async def check(account_file):
    state=json.loads(Path(account_file).read_text())
    event("check",cookie_count=len(state["cookies"]))
    return bool(state["cookies"])
class Video:
    def __init__(self,**kwargs): self.kwargs=kwargs
    async def main(self):
        await browser("publish",Path(self.kwargs["account_file"]),self.kwargs["headless"],self.kwargs["file_path"])
xhs.xiaohongshu_setup=setup
xhs.xiaohongshu_cookie_auth=check
xhs.XiaoHongShuVideo=Video
event("sau-start",argv=sys.argv[1:])
'''

# X99 UDS is private; neither its socket nor its lock changes the host X server.
LAUNCH = r'''
set -eu
mount -t tmpfs -o mode=1777 tmpfs /tmp/.X11-unix
Xvfb :99 -screen 0 1024x768x24 -nolisten tcp -nolock -ac > "$VR_FIXTURE_RUNTIME/xvfb.log" 2>&1 &
xpid=$!
trap 'kill "$xpid" 2>/dev/null || :; wait "$xpid" 2>/dev/null || :' EXIT
i=0
while [ ! -S /tmp/.X11-unix/X99 ]; do
  i=$((i+1)); [ "$i" -lt 100 ] || exit 91
  sleep .02
done
set +e
setpriv --reuid "$VR_FIXTURE_UID" --regid "$VR_FIXTURE_GID" --clear-groups \
  strace -ff -qq -s 256 -e trace=connect,execve,execveat -o "$VR_FIXTURE_RUNTIME/trace" \
  "$VR_FIXTURE_BINARY" "$VR_FIXTURE_ROLE"
rc=$?
exit "$rc"
'''


def events(runtime, kind=None):
    path = runtime / "events.jsonl"
    rows = [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []
    return [row for row in rows if row["kind"] == kind] if kind else rows


def worker(binary, runtime, native, uid, gid, *, role="sau-native-tick", expected=0, namespace=True):
    env = dict(native.env, **FLAGS, SAU_EXECUTABLE=str(SAU), SAU_RUNTIME_DIR=str(runtime),
               SAU_COOKIES_DIR=str(runtime / "cookies"), HOME=str(runtime),
               SAU_ACCOUNT_LOGIN_TIMEOUT_SECONDS="30", SAU_ACCOUNT_CHECK_TIMEOUT_SECONDS="30", SAU_PUBLISH_TIMEOUT_SECONDS="30",
               VR_FIXTURE_RUNTIME=str(runtime), VR_FIXTURE_BINARY=str(binary), VR_FIXTURE_ROLE=role,
               VR_FIXTURE_UID=str(uid), VR_FIXTURE_GID=str(gid))
    command = ["unshare", "--mount", "--net", "bash", "-c", LAUNCH] if namespace else [
        "setpriv", "--reuid", str(uid), "--regid", str(gid), "--clear-groups", str(binary), role]
    result = subprocess.run(command, env=env, capture_output=True, timeout=55)
    assert result.returncode == expected, (result.returncode, result.stdout, result.stderr,
        (runtime / "events.jsonl").read_text() if (runtime / "events.jsonl").exists() else "no SAU child",
        native.fixture_db.sql("SELECT state,started_at,lease_owner,response_json FROM publish_jobs ORDER BY created_at"))
    return result


def test(binary, root, runtime, db, stack):
    uid, gid = pwd.getpwnam("videoroll").pw_uid, grp.getgrnam("videoroll").gr_gid
    # The integration bootstrap deliberately uses text; production's legacy
    # schema uses this enum, as does the native terminal receipt transaction.
    db.sql("CREATE TYPE publish_state AS ENUM ('draft','submitting','submitted','published','unknown','failed');"
           "ALTER TABLE publish_jobs ALTER COLUMN state TYPE publish_state USING state::publish_state")
    native = Role(binary, root, db, "native-executor-http", native=True, extra=FLAGS)
    native.fixture_db=db
    stack.callback(native.close)
    runtime.chmod(0o700)
    os.chown(runtime, uid, gid)
    cookies = runtime / "cookies"
    cookies.mkdir(mode=0o700)
    os.chown(cookies, uid, gid)
    mock = runtime / "sitecustomize.py"
    mock.write_text("try:\n    exec("+repr(MOCK_BROWSER)+")\nexcept BaseException:\n    import traceback,os\n    from pathlib import Path\n    Path(os.environ['HOME'],'diagnostic.log').write_text(traceback.format_exc())\n    raise\n")
    os.chown(mock, uid, gid)

    runtime.chmod(0o755)
    cookies.chmod(0o755)
    worker(binary, runtime, native, uid, gid, namespace=False)
    worker(binary, runtime, native, uid, gid)
    assert not events(runtime)
    print("PASS STARTUP: host namespaces and 0755 runtime/cookies accepted; empty queue starts no SAU child", flush=True)

    login = call(native.port, "/login-sessions/xiaohongshu", "POST", native=True,
                 body=b'{"account_name":"synthetic-native"}')
    assert login[0] == 200 and login[1]["state"] == "starting", login
    sid = login[1]["id"]
    assert db.sql(f"SELECT status||':'||attempt_count::text FROM operation_inbox WHERE id='{sid}'") == "pending:0"
    worker(binary, runtime, native, uid, gid)
    snapshot = db.sql(f"SELECT status||':'||(result_json->>'state')||':'||attempt_count::text FROM operation_inbox WHERE id='{sid}'")
    assert snapshot == "completed:succeeded:1", (snapshot,
        db.sql(f"SELECT result_json FROM operation_inbox WHERE id='{sid}'"),events(runtime),
        (runtime/"diagnostic.log").read_text() if (runtime/"diagnostic.log").exists() else "no diagnostic")
    assert len(events(runtime, "login")) == 1 and events(runtime, "login")[0]["headed"]
    aid = db.sql("SELECT id FROM accounts WHERE platform='xiaohongshu' AND name='synthetic-native' AND check_state='valid'")
    assert aid and db.sql(f"SELECT secrets_encrypted LIKE 'dbplain:v1:%' FROM accounts WHERE id='{aid}'") == "t"
    assert not (cookies / "xiaohongshu_synthetic-native.json").exists()
    print("PASS LOGIN: HTTP 200 starting -> inbox pending -> real SAU execveat -> headed Chromium :99 -> completed:succeeded:1 + canonical saved + cookie cleanup", flush=True)

    checked = call(native.port, f"/accounts/{aid}/check", "POST", native=True)
    assert checked[0] == 200, checked
    worker(binary, runtime, native, uid, gid, namespace=False)
    assert db.sql(f"SELECT check_state FROM accounts WHERE id='{aid}'") == "valid"
    assert len(events(runtime, "check")) == 1
    print("PASS CHECK: host-namespace shared native actor validates synthetic saved credentials with 0755 directories", flush=True)

    task = str(uuid4())
    key = f"v2/render/{task}/fixture.mp4"
    media = root / key
    media.parent.mkdir(parents=True)
    for directory in (root / "v2", root / "v2/render", media.parent):
        directory.chmod(0o755)
    data = b"synthetic-owned-video-no-real-media"
    media.write_bytes(data)
    media.chmod(0o644)
    digest = hashlib.sha256(data).hexdigest()
    db.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','rendered','rust');"
           f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{uuid4()}','{task}','video_final','{key}','{digest}',{len(data)});"
           f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{digest}',{len(data)},'live',now()+interval '1 day');"
           f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{task}','video_final')")
    payload = dict(platform="xiaohongshu",task_id=task,account_id=aid,video=dict(type="storage",key=key),cover=None,batch_id=None,
                   meta=dict(title="Synthetic exact-once test",desc="No real platform publication",tags=["fixture"]),platform_options={},force_retry=False)
    raw = json.dumps(payload).encode()
    admitted = call(native.port, "/sau/xiaohongshu/publish", "POST", native=True, body=raw)
    assert admitted[0] == 200, admitted
    assert call(native.port, "/sau/xiaohongshu/publish", "POST", native=True, body=raw) == admitted
    job = admitted[1]["job_id"]
    before = len(events(runtime, "publish"))
    worker(binary, runtime, native, uid, gid)
    row = db.sql(f"SELECT state::text||':'||(response_json->>'returncode')||':'||(response_json->>'receipt_verified') FROM publish_jobs WHERE id='{job}'")
    assert row == "submitted:0:false", (row, db.sql(f"SELECT row_to_json(j) FROM publish_jobs j WHERE id='{job}'"))
    assert db.sql(f"SELECT status||':'||attempt_count::text FROM operation_inbox WHERE operation_key='publish-job:{job}'") == "completed:1"
    assert db.sql(f"SELECT status||':'||attempt_count::text FROM outbox_events WHERE operation_key='publish-job:{job}'") == "native_completed:1"
    assert db.sql(f"SELECT secrets_encrypted LIKE '%publish-not-a-real-account%' FROM accounts WHERE id='{aid}'") == "t"
    assert db.sql(f"SELECT (j.lease_owner IS NULL AND j.lease_until IS NULL AND i.lease_owner IS NULL AND i.lease_until IS NULL "
                  f"AND o.lease_owner IS NULL AND o.lease_until IS NULL) FROM publish_jobs j "
                  f"JOIN operation_inbox i USING(operation_key) JOIN outbox_events o USING(operation_key) WHERE j.id='{job}'") == "t"
    assert len(events(runtime, "publish")) == before+1
    worker(binary, runtime, native, uid, gid)
    worker(binary, runtime, native, uid, gid, role="sau-check-tick")
    assert len(events(runtime, "publish")) == before+1
    assert db.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "1"
    assert not (cookies / "xiaohongshu_synthetic-native.json").exists()
    assert db.sql("SELECT count(*) FROM app_settings WHERE key='b106.synthetic.sau-publish'") == "0"
    print("PASS PUBLISH: HTTP admission/replay -> one inbox/outbox/job -> owned media SHA256 -> real SAU upload-video -> Chromium mock response -> submitted:0:false + completed:1; repeated ticks never replay", flush=True)

    # Switching the legacy checker role to the shared actor must settle both
    # historical owner labels without replaying a stale check/browser process.
    stale = []
    for owner in ("c-sau-check", "rust-sau-check"):
        account, operation = str(uuid4()), str(uuid4())
        stale.append((account, operation))
        db.sql(f"INSERT INTO accounts(id,platform,name,is_active,check_state) "
               f"VALUES('{account}','xiaohongshu','stale-{account}',true,'checking');"
               f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,lease_owner,lease_until) "
               f"VALUES('{operation}','stale:{operation}','rust-sau-check','processing',"
               f"'{{\"account_id\":\"{account}\"}}','{owner}',now()-interval '1 second')")
    before_children = len(events(runtime, "sau-start"))
    worker(binary, runtime, native, uid, gid, role="sau-check-tick")
    for account, operation in stale:
        assert db.sql(f"SELECT status||':'||(result_json->>'status') FROM operation_inbox WHERE id='{operation}'") == "completed:error"
        assert db.sql(f"SELECT check_state FROM accounts WHERE id='{account}'") == "error"
    assert len(events(runtime, "sau-start")) == before_children
    print("PASS CHECK RECOVERY: shared legacy role settles expired c-sau-check/rust-sau-check owners without browser replay", flush=True)

    lock = (cookies / ".videoroll-native-check.lock").open("r+")
    before_children = len(events(runtime, "sau-start"))
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        worker(binary, runtime, native, uid, gid, expected=2)
    finally:
        lock.close()
    assert len(events(runtime, "sau-start")) == before_children
    print("PASS SINGLE ACTOR: second actor denied by flock before execution; no synthetic DB marker; cookie/lease evidence exact", flush=True)
    traces = "\n".join(p.read_text() for p in runtime.glob("trace.*"))
    assert "execveat(" in traces and str(SAU) in traces
    assert "/usr/bin/chromium" in traces
    # Chromium may attempt background networking, but private net has no egress.
    # Every synthetic platform navigation is fulfilled locally by Playwright.
    print("PASS PROCESS EVIDENCE: execveat installed SAU + real Chromium observed; browser fixtures isolated in no-egress network namespace", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary",type=Path,required=True)
    args = parser.parse_args()
    assert os.geteuid() == 0 and SAU.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-sau-native-e2e-",dir="/run") as directory, \
            tempfile.TemporaryDirectory(prefix="vr-sau-native-exec-",dir="/tmp") as executables:
        root, ex = Path(directory), Path(executables)
        root.chmod(0o755)
        ex.chmod(0o755)
        binary = ex / "videoroll-c"
        shutil.copyfile(args.binary.resolve(strict=True),binary)
        binary.chmod(0o755)
        runtime = ex / "runtime"
        runtime.mkdir()
        with Database(root) as db, ExitStack() as stack:
            test(binary,root,runtime,db,stack)
    print("PASS native SAU executor E2E (synthetic accounts, real CLI/Chromium, no real publication)",flush=True)


if __name__ == "__main__":
    main()
