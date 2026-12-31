#!/usr/bin/env python3
"""Compare C and Rust storage settings over HTTP using the same disposable PG18 DB."""
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import source_recovery_differential as fixture


STORAGE = "/api/v1/settings/storage"


def storage(port, query):
    req = Request(f"http://127.0.0.1:{port}{STORAGE}{query}",
                  headers={"x-videoroll-v2-internal-token": fixture.TOKEN})
    try:
        response = urlopen(req, timeout=10)
    except HTTPError as error:
        response = error
    with response:
        status = response.status
        data = json.load(response) if status == 200 else None
        return status, data


def verify(db, root, manual, scheduled, grace):
    base_env_for = fixture.env_for

    def env_for(instance_root, database):
        return dict(base_env_for(instance_root, database),
                    VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=manual,
                    VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP=scheduled,
                    FAILED_TASK_RESOURCE_RETENTION_HOURS=str(grace))

    with ExitStack() as stack:
        ports = []
        for label, binary in (("rust", fixture.RUST), ("c", fixture.C)):
            instance_root = root / label
            instance_root.mkdir(parents=True)
            with patch.object(fixture, "env_for", env_for):
                instance = fixture.start(binary.resolve(), instance_root, db)
            stack.callback(fixture.stop, instance)
            ports.append(instance[2])

        for days in (0, 24):
            fixture.sql(f"INSERT INTO app_settings(key,value_json) VALUES "
                        f"('storage.retention','{{\"asset_ttl_days\":{days}}}') "
                        "ON CONFLICT (key) DO UPDATE SET value_json=excluded.value_json")
            default = {"asset_ttl_days": days}
            manual_enabled = manual in ("true", "1")
            opted_in = dict(default, capabilities={
                "native_published_retention_enabled": days > 0,
                "terminal_cleanup_enabled": manual_enabled,
                "legacy_scheduled_cleanup_configured": manual_enabled and scheduled in ("true", "1"),
                "failed_retention_hours": grace,
                "manual_cleanup_batch_limit": 32,
            })
            for query, expected in (
                ("", default),
                ("?include_capabilities=false", default),
                ("?include_capabilities_extra=true", default),
                ("?include_capabilities=true", opted_in),
                ("?other=" + "x" * 80 + "&include_capabilities=%74rue", opted_in),
                ("?include_capabilities", None),
                ("?include_capabilities=1", None),
                ("?include_capabilities=true&include_capabilities=false", None),
            ):
                rust, c = [storage(port, query) for port in ports]
                assert rust == c == (200 if expected is not None else 400, expected), (query, rust, c)
                if expected is opted_in:
                    for _, data in (rust, c):
                        assert all(type(data["capabilities"][key]) is type(value)
                                   for key, value in expected["capabilities"].items()), data
            print(f"PASS TTL={days} manual={manual} scheduled={scheduled} grace={grace}: "
                  f"{json.dumps(opted_in, sort_keys=True)}", flush=True)


def main():
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-storage-capabilities-") as tmp:
            for index, config in enumerate((("false", "true", 48), ("1", "false", 72), ("true", "1", 96))):
                verify(db, Path(tmp) / str(index), *config)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
