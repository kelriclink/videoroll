#!/usr/bin/env python3
"""Differential tests against isolated C and Rust API processes, never production."""
import concurrent.futures
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[3]
C = Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",
                        ROOT / "backend/c/.deps/cmake-debug/videoroll-c"))
RUST = Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"])
TOKEN = secrets.token_hex(32)
DB_PASSWORD = secrets.token_hex(16)
CONTAINER = "videoroll-c-platforms-test-" + secrets.token_hex(6)
PATH = "/api/v1/settings/publish/platforms"
DEFAULTS = {"bilibili": True, "douyin": False, "xiaohongshu": False, "kuaishou": False}
GATE = {"VIDEOROLL_V2_ENABLE_SAU_PUBLISH": "true",
        "VIDEOROLL_V2_SOCIAL_PUBLISHER_URL": "http://127.0.0.1:9",
        "INTERNAL_API_SECRET": "isolated-test-secret",
        "VIDEOROLL_V2_SAU_STORAGE_ROOT": "/nonexistent-isolated-test"}

def shell(*args, **kwargs):
    return subprocess.check_output(args, text=True, **kwargs).strip()

def sql(query):
    return shell("docker", "exec", CONTAINER, "psql", "-U", "postgres",
                 "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query)

def reset(value=None):
    sql("DELETE FROM app_settings WHERE key='publish.platforms'")
    if value is not None:
        val = json.dumps(value).replace("'", "''")
        sql("INSERT INTO app_settings(key,value_json,version) VALUES"
            f"('publish.platforms','{val}'::jsonb,7)")

def state():
    raw = sql("SELECT json_build_array(value_json,version) FROM app_settings"
              " WHERE key='publish.platforms'")
    return json.loads(raw) if raw else None

def call(port, method="GET", path=PATH, payload=None, authenticated=True):
    headers = {}
    if authenticated:
        headers["X-VideoRoll-V2-Internal-Token"] = TOKEN
    body = None
    if payload is not None:
        body = json.dumps(payload).encode()
        headers["Content-Type"] = "application/json"
    req = Request(f"http://127.0.0.1:{port}{path}", data=body,
                  method=method, headers=headers)
    try:
        response = urlopen(req, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        raw = response.read()
        try:
            value = json.loads(raw)
        except ValueError:
            value = raw.decode(errors="replace")
        return response.status, value

def available_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]

def start(binary, directory, database_url, gate):
    port = available_port()
    env = {"PATH": os.environ["PATH"], "HOME": str(directory),
           "DATABASE_URL": database_url, "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}",
           "VIDEOROLL_V2_STORAGE_ROOT": str(directory),
           "VIDEOROLL_V2_INTERNAL_TOKEN": TOKEN, **gate}
    log = open(directory / (binary.name + ".log"), "ab")
    process = subprocess.Popen([str(binary), "api"], env=env, stdout=log, stderr=log)
    for _ in range(120):
        if process.poll() is not None:
            log.close()
            raise RuntimeError((directory / (binary.name + ".log")).read_text()[-2000:])
        try:
            if call(port, path="/health")[0] == 200:
                return process, log, port
        except OSError:
            pass
        time.sleep(.1)
    process.terminate()
    process.wait(timeout=5)
    log.close()
    raise RuntimeError("isolated API startup timeout")

def stop(instance):
    proc, log, _ = instance
    proc.terminate()
    try:
        proc.wait(timeout=8)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    log.close()

def typed_get(c,rust,enabled_gate):
    def put(expression):
        sql("INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms',"+
            expression+",7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
    def fingerprint():
        return sql("SELECT md5(to_jsonb(a)::text) FROM app_settings a WHERE key='publish.platforms'")
    expected=dict(DEFAULTS,bilibili=False,douyin=enabled_gate)
    error=(500,{"detail":"internal server error"})
    def pair(want):
        before=fingerprint();a,b=call(rust),call(c)
        assert a==b==want,(a,b,want)
        assert fingerprint()==before
    reset(None);pair((200,{"platforms":DEFAULTS}))
    for expression in ("'null'::jsonb","'true'::jsonb","'42'::jsonb","'[]'::jsonb","'\"str\"'::jsonb"):
        put(expression);pair((200,{"platforms":DEFAULTS}))
    put("""'{"bilibili":true,"bilibili":false,"douyin":true,"ignored":{"nested":[null,1,{"k":"值"}]}}'::jsonb""")
    pair((200,{"platforms":expected}))
    for depth,valid in ((125,True),(126,True),(127,False),(150,False)):
        put("jsonb_build_object('bilibili',false,'douyin',true,'ignored',(repeat('[',"+
            str(depth)+")||'0'||repeat(']',"+str(depth)+"))::jsonb)")
        pair((200,{"platforms":expected}) if valid else error)
    for value in ("1e309","-1e309"):
        put("jsonb_build_object('bilibili',false,'douyin',true,'ignored',"+value+"::numeric)")
        pair(error)
    # A conservative C-only hold for qualified-size/ambiguous extremes.
    # Rust still returns the four normalized flags; C generic500 does
    # not expose or copy the ignored JSONB field.
    for expression in ("jsonb_build_object('bilibili',false,'douyin',true,'ignored',1.1e308::numeric)",
                       "jsonb_build_object('bilibili',false,'douyin',true,'ignored',repeat('x',2097152))"):
        put(expression);before=fingerprint()
        assert call(rust)==(200,{"platforms":expected}) and call(c)==error
        assert fingerprint()==before
    print("PASS typed whole-JSONB GET gate:",enabled_gate,flush=True)

def exercise(c, rust, enabled_gate):
    typed_get(c,rust,enabled_gate)
    for initial in (None, {"bilibili": "false", "douyin": True},
                    {"bilibili": False, "xiaohongshu": True, "extra": "ignored"},
                    ["invalid legacy object"]):
        operations = [
            ("GET", PATH, None, True),
            ("PUT", PATH + "/bilibili", {"enabled": False}, True),
            ("PUT", PATH + "/douyin", {"enabled": True}, True),
            ("PUT", PATH + "/kuaishou", {"enabled": False}, True),
            ("PUT", PATH + "/ftp", {"enabled": True}, True),
            ("GET", PATH, None, False),
            ("PUT", PATH + "/bilibili", {"enabled": True}, False),
            ("GET", PATH, None, True),
        ]
        outputs = []
        for port in (rust, c):
            reset(initial)
            results = []
            for method, path, payload, authenticated in operations:
                results.append((call(port, method, path, payload, authenticated), state()))
            outputs.append(results)
        assert outputs[0] == outputs[1], (initial, enabled_gate, outputs)
        first = outputs[1][0][0]
        assert first[0] == 200 and set(first[1]["platforms"]) == set(DEFAULTS)
        assert outputs[1][2][0][0] == (200 if enabled_gate else 409)
        assert outputs[1][4][0][0] == 400
        assert outputs[1][5][0][0] == outputs[1][6][0][0] == 401
    # Path<String> accepts exact enum values after one percent decode. Test
    # the raw lexical forms admitted by the conservative Caddy experiment.
    encoded_results = []
    for port in (rust, c):
        reset(None)
        results = []
        for platform in DEFAULTS:
            for form in (platform, f"%{ord(platform[0]):02x}" + platform[1:],
                         "".join(f"%{ord(c):02x}" for c in platform),
                         "".join(f"%{ord(c):02X}" for c in platform)):
                response = call(port, "PUT", PATH + "/" + form + "?probe=%2F..%2F%3F", {"enabled": False})
                assert response[0] == 200, (platform, form, response)
                results.append((response, state()))
        before = state()
        unauthorized = call(port, "PUT", PATH + "/%62ilibili", {"enabled": True}, False)
        assert unauthorized[0] == 401 and state() == before
        results.append((unauthorized, state()))
        encoded_results.append(results)
    assert encoded_results[0] == encoded_results[1], encoded_results
    # Serde/Axum body errors differ in formatting; compare status only.
    for payload in ({}, {"enabled": None}, {"enabled": "true"}, []):
        reset(None)
        a = call(rust, "PUT", PATH + "/bilibili", payload)
        b = call(c, "PUT", PATH + "/bilibili", payload)
        assert a[0] == b[0] == 422, (payload, a, b)
        assert state() is None
    if enabled_gate:
        for port in (rust, c):
            reset(None)
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                responses = list(pool.map(lambda p: call(port, "PUT", PATH + "/" + p,
                                                           {"enabled": True}),
                                          ["douyin", "kuaishou"]))
            assert all(x[0] == 200 for x in responses)
            assert state() == [{"bilibili": True, "douyin": True, "xiaohongshu": False,
                                "kuaishou": True}, 2]
    print("PASS differential gate:", enabled_gate, flush=True)

created = False
try:
    shell("docker", "run", "-d", "--pull=never", "--name", CONTAINER,
          "-p", "127.0.0.1::5432", "-e", "POSTGRES_PASSWORD=" + DB_PASSWORD,
          "pgvector/pgvector:pg18")
    created = True
    for _ in range(120):
        if subprocess.run(["docker", "exec", CONTAINER, "pg_isready", "-h", "127.0.0.1", "-U", "postgres"],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            break
        time.sleep(.25)
    else:
        raise RuntimeError("disposable Postgres startup timeout")
    # Original V1 app_settings definition from bootstrap_legacy_for_integration.sql.
    sql("CREATE TABLE app_settings (key VARCHAR(255) PRIMARY KEY,"
        "value_json JSONB NOT NULL DEFAULT '{}'::jsonb,version INTEGER NOT NULL DEFAULT 1,"
        "updated_at TIMESTAMPTZ NOT NULL DEFAULT now())")
    dbport = shell("docker", "port", CONTAINER, "5432/tcp").splitlines()[0].rsplit(":", 1)[1]
    database_url = f"postgresql://postgres:{DB_PASSWORD}@127.0.0.1:{dbport}/postgres"
    with tempfile.TemporaryDirectory(prefix="videoroll-platforms-") as tmp:
        for gate in ({}, GATE):
            instances = []
            try:
                for binary in (RUST, C):
                    instances.append(start(binary, Path(tmp), database_url, gate))
                exercise(instances[1][2], instances[0][2], bool(gate))
            finally:
                for instance in reversed(instances):
                    stop(instance)
    print("PASS publish platform Rust/C response and persisted state differential")
finally:
    if created:
        subprocess.run(["docker", "rm", "-f", "-v", CONTAINER], check=True,
                       stdout=subprocess.DEVNULL)
