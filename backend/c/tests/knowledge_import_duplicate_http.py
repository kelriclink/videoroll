#!/usr/bin/env python3
"""Enabled Rust/C knowledge import duplicate Value semantics, private PG only.

Requires a C binary compiled with VR_WITH_KNOWLEDGE_WRITES=ON. Deliberately
no provider API key: original OpenAI term writes use the no-vector fallback
before any provider request. Tests both actual authenticated HTTP entrypoints.
"""
import json
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

import source_recovery_differential as f
import subtitle_dictionary_differential as d
from subtitle_knowledge_import_validate_differential import upload, MIME, P
from subtitle_knowledge_validate_differential import post

PAYLOAD = br'''{"items":[{"term":"discard","translation":"not imported"}],"items":[
  17,
  {"term":"discarded","term":"A-B","translation":"first","aliases":"old","aliases":"x|y",
   "sources":[{"name":"old","\u006eame":"new","nested":{"n":1,"n":2},"arr":[{"flag":true,"flag":false}]}]},
  {"term":"other","translation":"before","sources":[{"n":"first","n":"second"}]},
  {"term":"other","translation":"after","sources":[{"n":{"k":"old","k":"new"}}]},
  {"term":"skip","term":"","translation":"nonempty"},
  {"item_type":"term","item_type":"invalid"}
]}'''


def state():
    return json.loads(f.sql("SELECT coalesce(jsonb_agg(jsonb_build_object('term',term,'normalized',normalized_term,"
                            "'translation',translation,'aliases',aliases,'sources',sources,'embedding',embedding::text,"
                            "'model',embedding_model,'hash',embedding_text_hash) ORDER BY normalized_term),'[]') "
                            "FROM translation_knowledge_items"))


def exercise(binary, root, db, start, prefix, auth):
    f.sql("DELETE FROM translation_knowledge_items")
    env = dict(f.env_for(root, db), VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="true")
    assert "SUBTITLE_RAG_EMBEDDING_API_KEY" not in env
    with patch.object(f, "env_for", return_value=env):
        instance = start(binary, root, db)
    try:
        code, mime, receipt = post(instance[2], prefix + P, auth, upload(PAYLOAD, "duplicate.json"), MIME)
        assert (code, mime) == (200, "application/json"), (binary, code, receipt)
        ids = receipt.pop("ids")
        assert len(ids) == 3 and ids[0] != ids[1] and ids[1] == ids[2], ids
        assert receipt == {"format": "json", "parsed": 5, "imported": 3, "failed": 1, "skipped": 1,
                           "errors": [{"row": "5", "error": "invalid input: item_type must be term or document"}]}, receipt
        rows = state()
        assert rows == [
            {"term": "A-B", "normalized": "a b", "translation": "first", "aliases": ["x", "y"],
             "sources": [{"name": "new", "nested": {"n": 2}, "arr": [{"flag": False}]}],
             "embedding": None, "model": "", "hash": ""},
            {"term": "other", "normalized": "other", "translation": "after", "aliases": [],
             "sources": [{"n": {"k": "new"}}], "embedding": None, "model": "", "hash": ""},
        ], rows
        # Direct typed Upsert still rejects duplicate recognized fields; the
        # last-wins rule is specifically import's serde_json::Value phase.
        direct = post(instance[2], prefix + "/subtitle/knowledge/items", auth,
                      b'{"term":"discard","term":"untouched","translation":"test"}')
        assert direct[0] == 422 and state() == rows, direct
        if binary == f.C:
            # Existing object member boundary is retained before any effects.
            wide = json.dumps([{"term": "held", "translation": "no", "sources": [
                {str(i): i for i in range(129)}]}]).encode()
            code, _, body = post(instance[2], prefix + P, auth, upload(wide, "bounded.json"), MIME)
            assert code == 501 and state() == rows, (code, body)
        return receipt, rows
    finally:
        f.stop(instance)


def main():
    try:
        db = f.initialize()
        f.sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate','{\"rag_embedding_provider\":\"openai\"}'::jsonb) "
              "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-duplicate-") as temp:
            root = Path(temp)
            for start, prefix, auth in ((f.start, "/api/v1", d.API), (d.service, "", d.HEADER)):
                results = []
                for index, binary in enumerate((f.RUST, f.C)):
                    directory = root / f"{bool(prefix)}-{index}"
                    directory.mkdir()
                    results.append(exercise(binary, directory, db, start, prefix, auth))
                assert results[0] == results[1], prefix
                print("PASS recursive duplicate JSON import, typed duplicate refusal, durable state", prefix, flush=True)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
