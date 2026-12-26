"""Only run with the test-only linker-wrapped executable and isolated PG."""
from contextlib import ExitStack
from pathlib import Path
import subprocess
import tempfile
import source_recovery_differential as f
import subtitle_dictionary_differential as d
from subtitle_knowledge_validate_differential import post, encode
from bilibili_p2_admission_differential import init


def main():
    assert f.C.name == "asr-offline"
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = init(root)
        for start, prefix, auth in [(f.start, "/api/v1", d.API), (d.service, "", d.HEADER)]:
            instance = start(f.C, root, db)
            stack.callback(f.stop, instance)
            endpoint = prefix + "/subtitle/embedding/test"
            for dims, expected in [(2, 200), (3, 502), (0, 400)]:
                status, _, result = post(instance[2], endpoint, auth,
                    encode(dict(api_key="fixture", text="sample", dimensions=dims)))
                assert status == expected, (dims, status, result)
                if status == 502:
                    assert result == {"detail": "upstream temporarily unavailable"}, result
                if status == 200:
                    assert result["ok"] and result["dimensions"] == result["expected_dimensions"] == dims
            print("PASS", endpoint, flush=True)
            for kind, body in [("external", dict(base_url="https://example.org/v1/chat/completions")),
                               ("groq", {}), ("cloudflare", dict(account_id="example", model="@cf/test"))]:
                path = prefix + "/subtitle/asr/" + kind + "/test"
                if kind != "external":
                    status, _, result = post(instance[2], path, auth, encode(body))
                    assert status == 200 and not result["ok"] and "API key is not set" in result["error"], result
                status, _, result = post(instance[2], path, auth, encode(dict(body, api_key="fixture")))
                assert status == 200 and result["ok"], (kind, status, result)
                assert result["text"] == ("retry" if kind == "external" else "sample"), result
                print("PASS", path, flush=True)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
