#!/usr/bin/env python3
"""Real Rust/C bounded settings-before-effects checks on a disposable PG18.

Requires VR_WITH_KNOWLEDGE_WRITES=ON; no API key or provider call. The fault
case terminates only the uniquely observed C fixture PostgreSQL connection,
never a production connection. Fixture source; not run by source migration.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
from pathlib import Path
import subprocess
import tempfile
import time
from unittest.mock import patch
from uuid import uuid4

import source_recovery_differential as f
import subtitle_dictionary_differential as d
from subtitle_knowledge_validate_differential import post, encode

VALID = {"rag_embedding_provider": "openai", "rag_embedding_model": "snapshot-model",
         "rag_embedding_dimensions": 2, "rag_embedding_openai": {"timeout_seconds": 5,
         "unused_credential": "synthetic-unrelated-not-a-key"}}


def setting_expr(expr):
    # expr is fixed fixture SQL or an explicitly quoted fixture JSON literal.
    f.sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate'," + expr + ") "
          "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")


def valid():
    setting_expr(f.literal(json.dumps(VALID)) + "::jsonb")


def knowledge():
    return f.sql("SELECT md5(coalesce(jsonb_agg(to_jsonb(k) ORDER BY id),'[]')::text) "
                 "FROM translation_knowledge_items k")


def wait(check, seconds=2.5):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        result = check()
        if result:
            return result
        time.sleep(.025)
    raise AssertionError("private fixture lock/connection not observed")


@contextmanager
def settings_lock():
    label = "vr-snapshot-lock-" + uuid4().hex
    proc = subprocess.Popen(["docker", "exec", "-i", "-e", "PGAPPNAME=" + label, f.CONTAINER,
                             "psql", "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1"],
                            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        proc.stdin.write(b"BEGIN;LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE;\n")
        proc.stdin.flush()
        wait(lambda: f.sql("SELECT pid FROM pg_stat_activity WHERE application_name=" + f.literal(label)
                           + " AND state='idle in transaction'"))
        yield
    finally:
        if proc.poll() is None:
            try:
                proc.stdin.write(b"ROLLBACK;\n\\q\n")
                proc.stdin.flush()
            except (BrokenPipeError, ValueError):
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        if proc.stdin:
            proc.stdin.close()


def exercise(binary, directory, db, start, prefix, auth):
    f.sql("DELETE FROM translation_knowledge_items")
    uid = str(uuid4())
    f.sql("INSERT INTO translation_knowledge_items(id,item_type,term,normalized_term,translation,embedding,embedding_model,embedding_text_hash) "
          "VALUES('" + uid + "','term','fixture','fixture','old','[1,2]'::vector,'old:model','old-hash')")
    valid()
    env = dict(f.env_for(directory, db), VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="true")
    assert "SUBTITLE_RAG_EMBEDDING_API_KEY" not in env
    with patch.object(f, "env_for", return_value=env):
        instance = start(binary, directory, db)
    try:
        def call(path, obj):
            return post(instance[2], prefix + "/subtitle/knowledge/" + path, auth, encode(obj))
        item = {"term": "fixture", "translation": "new"}
        assert call("items", item) == (200, "application/json", {"id": uid})
        assert f.sql("SELECT embedding::text,embedding_model,embedding_text_hash FROM translation_knowledge_items") == "[1,2]|old:model|old-hash"
        before = knowledge()
        response = call("rebuild-embeddings", {})
        assert response[:2] == (200, "application/json"), response
        assert response[2] == {"total": 1, "updated": 0, "failed": 1, "skipped": 0,
                              "embedding_model": "openai:snapshot-model", "dimensions": 2,
                              "errors": [{"id": uid, "error": "stage is not available: OpenAI embedding API key is not set"}]}, response
        assert knowledge() == before
        # Full Value decode can fail even if the offending field is unrelated
        # to embedding settings. Original Rust fails before provider/write.
        for expression in ("jsonb_build_object('ignored',(repeat('[',150)||'0'||repeat(']',150))::jsonb)",
                           "jsonb_build_object('ignored',1e309::numeric)"):
            setting_expr(expression)
            for path, value in (("items", item), ("rebuild-embeddings", {})):
                result = call(path, value)
                assert result == (500, "application/json", {"detail": "internal server error"}), (binary, path, result)
                assert knowledge() == before
        if binary == f.C:
            # A parseable near-max f64 in unrelated config remains held
            # within the same conservative qualification as other settings reads.
            setting_expr("jsonb_build_object('ignored',1.1e308::numeric)")
            assert call("items", item)[0] == 501 and knowledge() == before
            valid()
            # Force an unknown release only on the private C read projection.
            # No actual provider/knowledge write may run after failed ACK.
            with settings_lock(), ThreadPoolExecutor(max_workers=1) as executor:
                future = executor.submit(call, "items", {"term": "fixture", "translation": "must not persist"})
                pid = wait(lambda: f.sql("SELECT pid FROM pg_stat_activity WHERE application_name='videoroll-c-backend' "
                                         "AND wait_event_type='Lock' AND query LIKE 'WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM app_settings%'") )
                assert pid.isdigit(), pid  # uniquely observed fixture connection
                assert f.sql("SELECT pg_terminate_backend(" + pid + "::int,5000)") == "t"
                assert future.result(timeout=8)[0] == 503
            assert knowledge() == before
            # Pool quarantined the dead slot; another private slot remains usable.
            assert call("rebuild-embeddings", {})[0] == 200 and knowledge() == before
    finally:
        f.stop(instance)


def main():
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-snapshot-") as temp:
            root = Path(temp)
            for start, prefix, auth in ((f.start, "/api/v1", d.API), (d.service, "", d.HEADER)):
                for i, binary in enumerate((f.RUST, f.C)):
                    directory = root / f"{bool(prefix)}-{i}"
                    directory.mkdir()
                    exercise(binary, directory, db, start, prefix, auth)
                print("PASS bounded snapshot, no-key stale vector, malformed Value and release quarantine", prefix, flush=True)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
