"""Run only with the linker-wrapped provider transport and private PG."""
from contextlib import ExitStack
from pathlib import Path
import json
import subprocess
import tempfile
import source_recovery_differential as f
import subtitle_dictionary_differential as d
from subtitle_knowledge_validate_differential import post, encode
from bilibili_p2_admission_differential import init


def setting(key, value):
    f.sql("INSERT INTO app_settings(key,value_json,version) VALUES(" + f.literal(key) +
          "," + f.literal(json.dumps(value)) + "::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")


def main():
    assert f.C.name == "asr-offline"
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = init(root)
        setting("subtitle.model_providers", {"providers": [
            {"id": "p", "base_url": "https://example.org/v1", "models": [{"id": "m"}]}]})
        setting("subtitle.translate", {"default_provider": "index_translate"})
        for start, prefix, auth in [(f.start, "/api/v1", d.API), (d.service, "", d.HEADER)]:
            instance = start(f.C, root, db)
            stack.callback(f.stop, instance)
            path = prefix + "/subtitle/translate/test"

            def check(text, expected, translation=None):
                status, _, result = post(instance[2], path, auth, encode({"text": text}))
                assert status == expected, (path, text, status, result)
                if expected == 200:
                    assert result == {"translated_text": translation}, result

            profile = dict(translate_provider="openai", translate_model_provider_id="p", translate_model_id="m")
            setting("subtitle.auto_profile", profile)
            check(" ", 400)
            check("test", 200, "result")
            check("fallback-test", 200, "fallback-test")
            check("empty-test", 502)
            setting("subtitle.auto_profile", dict(profile, translate_model_id="missing"))
            check("test", 404)
            setting("subtitle.auto_profile", {})
            check("test", 200, "index result")
            print("PASS", path, flush=True)
        assert f.sql("SELECT count(*) FROM ai_usage_events WHERE operation='subtitle_translate_test'") == "6"
        assert f.sql("SELECT count(*) FROM ai_usage_events WHERE operation='index_translate_test'") == "2"
        assert f.sql("SELECT sum(total_tokens) FROM ai_usage_events") == "20"
        print("PASS usage receipts and token totals")


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
