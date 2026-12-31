#!/usr/bin/env python3
"""Compare normalized review subtitles on Rust and C using disposable PG18.

Every input uses a blocked title so neither API can call a model server.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as fixture


def compact(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(",", ":"))


def main():
    rules = {"enabled": True, "blocked_words": ["Blocked", "一", "二", "三", "万", "万一", "Ⅳ"], "ai_rules": ""}
    meta = {"title": "Blocked", "desc": "", "typeid": 180, "tags": ["fixture"], "copyright": 1}
    # The review fingerprint includes Rust's normalized publish metadata defaults.
    normalized_meta = dict(meta, source="", dynamic="", desc_format_id=9999, no_reprint=1,
                           web_os=3, subtitle={"open": 0, "lan": ""})
    cases = [
        ("\ufeff１\n00:00:00,000 --> 00:00:01,000\n一\n二\n三\n万\n万一\nⅣ\n②\n42\n", "一 二 三 万 万一"),
        ("1\n00:00:00,000 --> 00:00:01,000\n{left{inner}right <b>二</b>\\N<>{}\n{{三\n",
         "{leftright 二 <> {{三"),
        ("<" * 131072 + "一\n", "<" * 131072 + "一"),
    ]
    instances = []
    try:
        db = fixture.initialize()
        fixture.sql("INSERT INTO app_settings(key,value_json,version)"
                    f" VALUES('publish.review.settings',{fixture.literal(compact(rules))},1)")
        with tempfile.TemporaryDirectory(prefix="vr-review-subtitle-") as tmp:
            root = Path(tmp)
            try:
                for binary in (fixture.RUST, fixture.C):
                    instances.append(fixture.start(binary, root, db))
                for raw, expected in cases:
                    fingerprints = []
                    reports = []
                    for _, _, port in instances:
                        task_id = uuid4()
                        key = f"v2/sub/{task_id}/fixture.srt"
                        path = root / key
                        path.parent.mkdir(parents=True)
                        path.write_text(raw, encoding="utf-8")
                        fixture.sql("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)"
                                    f" VALUES('{task_id}','local','own','ready_for_review','rust');"
                                    "INSERT INTO assets(id,task_id,kind,storage_key)"
                                    f" VALUES('{uuid4()}','{task_id}','subtitle_srt','{key}')")
                        report = review(port, task_id, meta)
                        assert report["checked_at"]
                        del report["checked_at"]
                        assert report["review_mode"] == "blocked_words" and not report["ok"], report
                        assert report["subtitle_chars"] == len(expected), report
                        assert report["matched_blocked_words"] == [
                            word for word in rules["blocked_words"] if word == "Blocked" or word in expected
                        ], report
                        reports.append(report)
                        fingerprints.append(fixture.sql("SELECT publish_review_fingerprint FROM tasks"
                                                        f" WHERE id='{task_id}'"))
                    exact = hashlib.sha256(compact({"revision": 3, "meta": normalized_meta,
                                                  "rules": rules, "subtitle": expected}).encode()).hexdigest()
                    assert fingerprints[0] == fingerprints[1] == exact, fingerprints
                    assert reports[0] == reports[1], reports
                assert fixture.sql("SELECT count(*) FROM ai_usage_events") == "0"
                print(f"PASS {len(cases)} PG18 Rust/C review subtitle cases: matched words, exact UTF-8 fingerprint, no model calls")
            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)


def review(port, task_id, meta):
    from urllib.error import HTTPError
    from urllib.request import Request, urlopen

    req = Request(f"http://127.0.0.1:{port}/api/v1/tasks/{task_id}/actions/publish_review",
                  data=compact({"meta": meta}).encode(), headers={
                      "x-videoroll-v2-internal-token": fixture.TOKEN,
                      "content-type": "application/json",
                  })
    try:
        with urlopen(req, timeout=15) as response:
            return json.load(response)
    except HTTPError as error:
        raise AssertionError((error.code, error.read())) from error


if __name__ == "__main__":
    main()
