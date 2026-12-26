"""C recheck admission with isolated PG and a Rust checker using a fake CLI."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from uuid import UUID, uuid4
import argparse
import tempfile
import subprocess
import time
import sau_native_read_differential as http
from bilibili_p2_admission_differential import init

f = http.f


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--via-api", action="store_true")
    args = parser.parse_args()
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = init(root)
        old = http.env

        def launch(binary, **options):
            with patch.object(http, "env", lambda *a: dict(old(*a), **options)):
                item = http.launch(binary, root, db)
            stack.callback(http.stop, item)
            return item[2]

        c = launch(f.C, VIDEOROLL_C_SAU_EXTERNAL_CHECKER="true")
        if args.via_api:
            original = f.env_for
            api_root = root / "api"
            api_root.mkdir()
            with patch.object(f, "env_for", lambda *a: dict(original(*a),
                    VIDEOROLL_V2_SOCIAL_PUBLISHER_URL=c, INTERNAL_API_SECRET=http.SECRET.strip())):
                api = f.start(f.C, api_root, db)
            stack.callback(f.stop, api)
        aid = str(uuid4())
        path = f"/accounts/{aid}/check"

        def check(base, auth=http.AUTH):
            return http.call(base, path, "POST", auth)

        assert check(c, {}).status == 401
        assert check(c).status == 404
        f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) VALUES('{aid}','douyin','fixture','dbplain:v1:{{\"cookies\":[],\"origins\":[]}}',false,'unchecked')")
        assert check(c).status == 400
        f.sql(f"UPDATE accounts SET is_active=true,check_state='checking' WHERE id='{aid}'")
        assert check(c).status == 409
        f.sql(f"UPDATE accounts SET check_state='unchecked' WHERE id='{aid}'")
        with ThreadPoolExecutor(max_workers=2) as pool:
            a, b = list(pool.map(check, [c, c]))
        assert a == b and a.status == 200, (a, b)
        assert a.body["account"]["check_state"] == "queued"
        if args.via_api:
            base = f"http://127.0.0.1:{api[2]}/api/v1/settings/publish/social"
            headers = {"x-videoroll-v2-internal-token": f.TOKEN}
            assert http.call(base, path, "POST", headers) == a
            print("PASS C API -> native SAU: same pending receipt", flush=True)
        op = str(UUID(a.body["check_job_id"]))
        assert f.sql("SELECT count(*) FROM operation_inbox WHERE runtime_engine='rust-sau-check'") == "1"
        print("PASS admission and concurrent pending reuse", flush=True)
        (root/"cookies").mkdir()
        cli = root/"mock"
        cli.write_text('#!/bin/sh\ntest "$*" = "douyin check --account fixture" || exit 2\ntouch invoked\n')
        cli.chmod(0o700)
        rust = launch(http.RUST, VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK="true",
                      SAU_EXECUTABLE=str(cli), SAU_RUNTIME_DIR=str(root), SAU_COOKIES_DIR=str(root/"cookies"))
        for _ in range(40):
            if f.sql(f"SELECT status FROM operation_inbox WHERE id='{op}'") == "completed":
                break
            time.sleep(.2)
        else:
            raise AssertionError("Rust checker did not finish C admission")
        assert (root/"invoked").exists()
        assert not (root/"cookies/douyin_fixture.json").exists()
        f.sql(f"UPDATE accounts SET is_active=false WHERE id='{aid}'")
        assert check(c) == check(rust)
        print("PASS Rust worker consumed C job and cleaned up")


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
