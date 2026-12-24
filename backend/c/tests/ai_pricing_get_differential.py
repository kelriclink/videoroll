#!/usr/bin/env python3
"""Actual pricing GET on isolated Rust/C API binaries and private PG18."""
import json
from pathlib import Path
import subprocess
import tempfile

import source_recovery_differential as fixture
from read_precision_differential import request, shape

PATH = "/operations/ai-usage/pricing"
KEY = "ai.usage.pricing"
INTERNAL = {"detail": "internal server error"}


def reset(raw=None):
    fixture.sql(f"DELETE FROM app_settings WHERE key='{KEY}'")
    if raw is not None:
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES "
                    f"('{KEY}',{fixture.literal(raw)}::jsonb,7)")


def state():
    return fixture.sql("SELECT md5(value_json::text)||':'||version::text||':'||updated_at::text "
                       f"FROM app_settings WHERE key='{KEY}'")


def main():
    instances = []
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="videoroll-ai-pricing-get-") as tmp:
            directory = Path(tmp)
            try:
                for index, binary in enumerate((fixture.RUST, fixture.C)):
                    root = directory / str(index)
                    root.mkdir()
                    instances.append(fixture.start(binary, root, db))

                def get(authenticated=True):
                    before = state()
                    result = [request(instance[2], PATH, authenticated=authenticated)
                              for instance in instances]
                    assert state() == before, "GET changed pricing setting"
                    return result

                def compare(expected, raw=None):
                    reset(raw)
                    rust, c = get()
                    assert rust == c and shape(rust[2]) == shape(c[2]), (raw, rust, c)
                    assert rust[0] == expected, (raw, rust, c)
                    if expected == 500:
                        assert rust[2] == INTERNAL, (rust, c)
                    return rust[2]

                for raw in (None, "null", "[]", "true", '"scalar"', "42", "{}",
                            '{"models":null}', '{"models":[]}', '{"models":false}',
                            '{"models":"text"}', '{"models":123}'):
                    assert compare(200, raw) == {"models": {}}
                print("PASS missing and 11 arbitrary root/model fallback cases", flush=True)

                cases = [
                    {"models": {"a": {"input_per_million_usd": .15,
                                     "output_per_million_usd": 2.125}}},
                    {"models": {"a": {"nested": [True, None, {"中": "值"}],
                                     "signed": -(2**63), "unsigned": 2**64 - 1}},
                     "ignored": {"private": "fixture-only"}},
                    {"models": {"x": [0, 0.0, -1.5, 999999999999999,
                                      0.00000000000001, 0.12345678901234]}},
                    {"models": {"opaque": "not a rates object", "bool": False,
                                "null": None, "object": {}, "array": []}},
                    {"models": {}, "ignored": {"big_but_finite": 1e200}},
                ]
                for value in cases:
                    result = compare(200, json.dumps(value, ensure_ascii=False))
                    assert result == {"models": value["models"]}, result
                # PostgreSQL preserves the scale of decimal numeric values.
                assert compare(200, '{"models":{"a":[1.00,0.0000,0.125]}}') == {
                    "models": {"a": [1.0, 0.0, 0.125]}}
                print("PASS six opaque models/number projection cases", flush=True)

                nested = "[" * 130 + "0" + "]" * 130
                for raw in ('{"models":{},"ignored":1e309}',
                            '{"models":{},"ignored":-1e309}',
                            '{"models":{"a":1e309}}',
                            '{"models":{"a":-1e309}}',
                            '{"models":{},"ignored":' + nested + '}',
                            '{"models":{"a":' + nested + '}}',
                            '{"models":42,"ignored":1e309}'):
                    compare(500, raw)
                print("PASS seven invalid whole JSONB Value cases", flush=True)

                for raw in ('{"models":{"a":18446744073709551616}}',
                            '{"models":{"a":-9223372036854775809}}',
                            '{"models":{"a":0.1234567890123456789}}',
                            '{"models":{},"ignored":1.2e308}'):
                    reset(raw)
                    rust, c = get()
                    assert rust[0] == 200 and c[0] == 500 and c[2] == INTERNAL, (raw, rust, c)
                reset('{"models":{}}')
                fixture.sql(f"UPDATE app_settings SET value_json=jsonb_set(value_json,"
                            f"ARRAY['ignored'],to_jsonb(repeat('x',2097153))) WHERE key='{KEY}'")
                rust, c = get()
                assert rust[0] == 200 and c[0] == 500 and c[2] == INTERNAL, (rust, c)
                print("PASS five conservative bounded holds", flush=True)

                rust, c = get(authenticated=False)
                assert rust[0] == c[0] and rust[0] in (401, 403), (rust, c)
                print("PASS existing authorization and immutable version/value/time", flush=True)
            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
