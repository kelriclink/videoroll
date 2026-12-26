#!/usr/bin/env python3
"""Fixture source only: exact private socket PG; no model/Bilibili/network."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f
from bilibili_p2_admission_differential import init

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture-netns", required=True, action="store_true")
    parser.parse_args()
    assert len(f.sh("ip", "-o", "link", "show").splitlines()) == 1 and not f.sh("ip", "route", "show")
    binary = Path(os.environ["VIDEOROLL_BILI_RECOMMEND_DB_FIXTURE"]).resolve(strict=True)
    try:
        with tempfile.TemporaryDirectory(prefix="vr-bili-recommend-") as temp:
            root = Path(temp)
            db = init(root)
            marker = uuid4().hex
            f.sql(f"CREATE TABLE bili_recommend_fixture_marker(marker text PRIMARY KEY);"
                  f"INSERT INTO bili_recommend_fixture_marker VALUES('{marker}')")
            values = {
                "bilibili.auth": {"cookie_enc": "dbplain:v1:SESSDATA=synthetic-session; bili_jct=synthetic-xsrf",
                                   "unrelated": "MUST-NOT-PROJECT"},
                "subtitle.auto_profile": {"translate_provider": "openai", "translate_model_provider_id": "fixture-provider",
                                          "translate_model_id": "fixture-model", "unrelated": "MUST-NOT-PROJECT"},
                "subtitle.translate": {"default_provider": "openai", "unrelated": "MUST-NOT-PROJECT"},
                "subtitle.model_providers": {"providers": [
                    {"id": "fixture-provider", "base_url": "https://fixture.invalid/v1",
                     "api_key_enc": "dbplain:v1:synthetic-provider-key", "models": [{"id": "fixture-model"}],
                     "unrelated": "MUST-NOT-PROJECT"},
                    {"id": "other-provider", "base_url": "https://other.invalid/v1",
                     "api_key_enc": "dbplain:v1:MUST-NOT-PROJECT", "models": [{"id": "fixture-model"}]}]},
                "bilibili.tags.11111111-1111-4111-8111-111111111111": {"summary": "  synthetic summary  "},
            }
            for key, value in values.items():
                f.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES({f.literal(key)},"
                      f"{f.literal(json.dumps(value))}::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
            fingerprint = "SELECT md5(COALESCE(jsonb_agg(to_jsonb(s) ORDER BY key),'[]')::text) FROM app_settings s"
            before = f.sql(fingerprint)
            env = {"PATH": os.environ["PATH"], "VR_BILI_RECOMMEND_FIXTURE_DATABASE_URL": db,
                   "VR_BILI_RECOMMEND_FIXTURE_ROOT": str(root), "VR_BILI_RECOMMEND_FIXTURE_MARKER": marker}
            result = subprocess.run([str(binary)], env=env, capture_output=True, timeout=60)
            assert result.returncode == 0 and b"PASS scoped" in result.stdout, result.returncode
            assert f.sql(fingerprint) == before
            print("PASS scoped read-only recommendation DB fixture (no provider or usage write)")
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)

if __name__ == "__main__":
    main()
