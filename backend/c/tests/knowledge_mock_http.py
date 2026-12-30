"""Private pgvector DB and linker-wrapped HTTPS, both authenticated routes."""
from contextlib import ExitStack
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch
import source_recovery_differential as f
import subtitle_dictionary_differential as d
from uuid import uuid4
from subtitle_knowledge_validate_differential import post, encode
from bilibili_p2_admission_differential import init
from translate_mock_http import setting

MIME = "multipart/form-data; boundary=fixture"

def upload(data, name="test.json"):
    return (f'--fixture\r\nContent-Disposition: form-data; name="file"; filename="{name}"\r\n\r\n'.encode()
            + data + b"\r\n--fixture--\r\n")


def exercise(port, prefix, auth):
    source, entry = str(uuid4()), str(uuid4())
    f.sql(f"""DELETE FROM translation_knowledge_items;
        INSERT INTO translation_dictionary_sources(id,name,slug) VALUES('{source}','{source}','{source}');
        INSERT INTO translation_dictionary_entries(id,source_id,source_lang,target_lang,term,normalized_term,translations,translation_text)
        VALUES('{entry}','{source}','en','zh','sample PCB','sample pcb','[""," 电路板 "]','ignored')""")

    def configure(dims):
        setting("subtitle.translate", dict(rag_embedding_dimensions=dims,
                rag_embedding_model="mock", rag_embedding_openai=dict(timeout_seconds=5)))
    configure(2)

    def call(path, value, expected=200):
        raw = isinstance(value, bytes)
        code, _, result = post(port, prefix + "/subtitle/" + path, auth,
                               value if raw else encode(value), MIME if raw else "application/json")
        assert code == expected, (path, code, result)
        return result

    items = "knowledge/items"
    term = dict(term="sample-chip", translation="芯片")
    key = call(items, term)["id"]
    def vector():
        return f.sql("SELECT embedding::text,embedding_model,embedding_text_hash FROM translation_knowledge_items WHERE id='" + key + "'")
    original = vector()
    assert "[0.125,0.25]" in original and "openai:mock" in original, original
    configure(3)
    assert call(items, dict(term="sample_chip", translation="芯片二"))["id"] == key
    assert vector() == original
    doc = dict(item_type="document", title="sample text", content="sample content")
    call(items, doc, 502)
    assert f.sql("SELECT count(*) FROM translation_knowledge_items") == "1"
    configure(2)
    call(items, doc)
    print("PASS", prefix, "item, document, dedupe, vector fallback", flush=True)
    receipt = call("knowledge/import", upload(encode([term, {}, dict(term="sample", translation="例")])))
    assert receipt["imported"] == 2 and receipt["skipped"] == 1 and receipt["ids"][0] == key, receipt
    print("PASS", prefix, "import", flush=True)
    promoted = call("dictionaries/promote", dict(entry_id=entry))["knowledge_item_id"]
    assert f.sql("SELECT embedding_model FROM translation_knowledge_items WHERE id='" + promoted + "'") == "openai:mock"
    print("PASS", prefix, "promotion", flush=True)
    rebuild = "knowledge/rebuild-embeddings"
    call(rebuild, dict(limit=0), 400)
    result = call(rebuild, dict(item_type="term", limit=2))
    assert result["total"] == result["updated"] == 2, result
    configure(3)
    previous = vector()
    result = call(rebuild, {})
    assert result["failed"] == result["total"] == 4 and len(result["errors"]) == 4, result
    assert vector() == previous
    print("PASS", prefix, "rebuild, filters, failed rows", flush=True)
    configure(2)
    csv = upload(b"term,translation,aliases\nsample CSV,example,a|b;c\n", "a.csv")
    srt = upload(b"1\n00:00:00,000 --> 00:00:01,000\nsample subtitle\n", "sample.srt")
    for data, fmt in [(csv, "csv"), (srt, "srt")]:
        result = call("knowledge/import", data)
        assert result["format"] == fmt and result["imported"] == 1, result
    assert f.sql("SELECT aliases FROM translation_knowledge_items WHERE term='sample CSV'") == '["a", "b", "c"]'
    assert f.sql("SELECT content FROM translation_knowledge_items WHERE created_by='bulk:srt'") == "sample subtitle"
    # Reject one update inside the database. Other rows must still commit.
    f.sql(f"""ALTER TABLE translation_knowledge_items ADD CONSTRAINT reject_mock
        CHECK (id <> '{key}' OR embedding_model <> 'openai:next')""")
    try:
        setting("subtitle.translate", dict(rag_embedding_dimensions=2, rag_embedding_model="next"))
        result = call(rebuild, {})
        assert result["updated"] == 5 and result["failed"] == 1, result
        assert result["errors"][0]["id"] == key, result
        assert f.sql("SELECT count(*) FROM translation_knowledge_items WHERE embedding_model='openai:next'") == "5"
    finally:
        f.sql("ALTER TABLE translation_knowledge_items DROP CONSTRAINT reject_mock")
    print("PASS", prefix, "per-row savepoint recovery", flush=True)
    # An oversized per-attempt timeout must be capped, not reject every row.
    setting("subtitle.translate", dict(rag_embedding_dimensions=2, rag_embedding_model="mock",
                                       rag_embedding_openai=dict(timeout_seconds=600)))
    assert call(items, term)["id"] == key
    f.sql("ALTER TABLE translation_knowledge_items ADD CONSTRAINT fail_insert CHECK (term <> 'sample reject')")
    try:
        batch = [dict(term="sample reject", translation="bad"), term]
        result = call("knowledge/import", upload(encode(batch)))
        assert result["ids"] == [key] and result["failed"] == 1, result
        assert result["errors"][0]["row"] == "1", result
    finally:
        f.sql("ALTER TABLE translation_knowledge_items DROP CONSTRAINT fail_insert")
    print("PASS", prefix, "deadline cap and confirmed rollback", flush=True)
    setting("subtitle.translate", dict(rag_embedding_provider="local"))
    call(items, dict(term="unavailable", translation="保留"), 502)
    assert f.sql("SELECT count(*) FROM translation_knowledge_items") == "6"
    print("PASS", prefix, "CSV, SRT, local provider unavailable", flush=True)


def compare_no_key(root, db):
    setting("subtitle.translate", {"rag_embedding_provider": "openai"})
    env = dict(f.env_for(root, db), VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="1")
    batch = upload(encode([dict(term="A-B", translation="first"), {},
                           dict(item_type="document", title="no key"),
                           dict(term="A_B", translation="second", aliases="x|y;z"),
                           dict(term="a", translation="b", confidence="invalid")]))
    results = []
    for binary in (f.RUST, f.C):
        f.sql("DELETE FROM translation_knowledge_items")
        with patch.object(f, "env_for", return_value=env):
            instance = f.start(binary, root, db)
        try:
            path = "/api/v1/subtitle/knowledge/"
            code, _, result = post(instance[2], path + "import", d.API, batch, MIME)
            assert code == 200, (binary, code, result)
            ids = result.pop("ids")
            assert len(ids) == 2 and ids[0] == ids[1], result
            row = f.sql("SELECT normalized_term,translation,aliases,created_by,embedding_model,embedding FROM translation_knowledge_items")
            assert "second" in row, row
            code, _, rebuild = post(instance[2], path + "rebuild-embeddings", d.API, b"{}")
            assert code == 200 and rebuild["failed"] == 1, (code, rebuild)
            assert rebuild["errors"][0].pop("id") == ids[0]
            setting("subtitle.translate", dict(rag_embedding_provider="local", rag_embedding_model="fixture-missing-model"))
            code, _, missing = post(instance[2], path + "items", d.API,
                                    encode(dict(term="unavailable", translation="保留")))
            assert code == 502, (binary, code, missing)
            assert f.sql("SELECT count(*) FROM translation_knowledge_items") == "1"
            setting("subtitle.translate", {"rag_embedding_provider": "openai"})
            results.append((result, row, rebuild))
        finally:
            f.stop(instance)
    assert results[0] == results[1], results
    print("PASS Rust/C no-key mixed import and rebuild", flush=True)
    instance = f.start(f.C, root, db)
    try:
        for path, data, mime in [
            ("knowledge/import", batch, MIME),
            ("knowledge/items", encode(dict(term="new", translation="new")), "application/json"),
            ("knowledge/rebuild-embeddings", b"{}", "application/json"),
            ("dictionaries/promote", encode(dict(entry_id=str(uuid4()))), "application/json")
        ]:
            code, _, result = post(instance[2], "/api/v1/subtitle/" + path, d.API, data, mime)
            assert code == 409, (path, code, result)
        assert f.sql("SELECT count(*) FROM translation_knowledge_items") == "1"
        print("PASS all four write gates", flush=True)
    finally:
        f.stop(instance)


def main():
    assert f.C.name == "asr-offline"
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = init(root)
        compare_no_key(root, db)
        env = dict(f.env_for(root, db), SUBTITLE_RAG_EMBEDDING_API_KEY="fixture",
                   VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="true")
        with patch.object(f, "env_for", return_value=env):
            for start, prefix, auth in [(f.start, "/api/v1", d.API), (d.service, "", d.HEADER)]:
                instance = start(f.C, root, db)
                stack.callback(f.stop, instance)
                exercise(instance[2], prefix, auth)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
