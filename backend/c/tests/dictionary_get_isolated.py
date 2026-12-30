#!/usr/bin/env python3
"""Rust/C dictionary GET parity: synthetic data, no imports, writes or providers over HTTP."""
from urllib.parse import urlencode
from uuid import uuid4

from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER
from paired_read_fixture import JSON, paired_readers, request, same, snapshot

BASE = "/subtitle/dictionaries/"
TABLES = ("translation_dictionary_sources", "translation_dictionary_entries",
          "operation_inbox", "outbox_events", "vr2_events")
PLAIN = "text/plain; charset=utf-8"


def seed(fixture):
    s1,s2,e1,e2,e3=[str(uuid4()) for _ in range(5)]
    fixture.sql(f"""INSERT INTO translation_dictionary_sources
      (id,name,slug,description,domain,priority,enabled,metadata,created_at,updated_at)
      VALUES ('{s1}','Circuit Dictionary','circuit','electrical engineering','electronics',80,true,
      '{{"nested":[1,2]}}','2026-01-01T00:00:00Z','2026-01-02T00:00:00Z'),
      ('{s2}','General','general','broad vocabulary','general',25,false,'{{}}',
      '2026-01-01T00:00:00Z','2026-01-03T00:00:00Z');
      INSERT INTO translation_dictionary_entries
      (id,source_id,source_lang,target_lang,term,normalized_term,translations,
       translation_text,definition,domain,quality,enabled,usage_count,created_at,updated_at)
      VALUES ('{e1}','{s1}','en','zh','PCB','pcb','["",null,7,"　"," 电路板 ","走线"]',
      '电路板','printed circuit board','hardware',0.95,true,3,'2026-01-01Z','2026-01-03Z'),
      ('{e2}','{s1}','en','zh','PCB trace','pcb trace','["走线"]','走线','circuit',
       'electronics',0.82,false,2,'2026-01-01Z','2026-01-02Z'),
      ('{e3}','{s2}','de','zh','Leiterplatte','leiterplatte','{{"bad":1}}','电路板',
       'foreign','general',0.1,true,0,'2026-01-01Z','2026-01-04Z');""")
    return s1, s2, e1, e2, e3


def verify(ports, prefix, headers, ids):
    s1, s2, e1, e2, e3 = ids
    count = 0

    def pair(route, params=(), status=200, media=JSON, auth=headers):
        nonlocal count
        query = params if isinstance(params, str) else urlencode(params)
        path = prefix + BASE + route + ("?" + query if query else "")
        rust, c = [request(port, path, auth, "GET") for port in ports]
        assert same(rust, c) and rust[:2] == (status, media), (path, rust, c)
        count += 1
        return rust[2]

    def selected(route, params, want):
        data = pair(route, params)
        assert [item["id"] for item in data] == want, (route, params, data)

    def invalid(route, params, reason):
        expected = "Failed to deserialize query string: " + reason
        assert pair(route, params, 400, PLAIN) == expected.encode()

    presets = pair("import-presets")
    assert [item["key"] for item in presets] == ["ecdict"]
    assert pair("import-presets", "limit=bad&enabled=bad") == presets
    assert pair("sources")[0]["metadata"] == {"nested": [1, 2]}
    rows = pair("entries")
    assert rows[0]["translations"] == [" 电路板 ", "走线"] and rows[0]["usage_count"] == 3
    assert rows[2]["translations"] == []
    for params, want in (
        ({"q": "　Circuit　"}, [s1]), ({"q": "electrical engineering"}, [s1]),
        ({"enabled": "false"}, [s2]), ({"q": "missing"}, []),
        ("offset=no&offset=1&source_id=bad&source_id=x&domain=a&domain=b", [s1, s2]),
    ):
        selected("sources", params, want)
    for params, want in (
        ({"source_id": s2}, [e3]), ({"q": "PCB"}, [e1, e2]), ({"q": " 电路板 "}, [e1, e3]),
        ({"enabled": "false"}, [e2]), ({"source_lang": "de"}, [e3]),
        ({"source_lang": ""}, [e1, e2, e3]), ({"source_lang": "　"}, []),
        ({"target_lang": "missing"}, []), ({"domain": "electronics"}, [e1, e2]),
        ({"domain": "hardware"}, [e1]), ({"offset": 1, "limit": 1}, [e2]),
        ({"limit": 0, "offset": -9}, [e1]), ({"offset": 2**63 - 1}, []),
        ({"offset": "0" * 80 + "1"}, [e2, e3]), ({"offset": -(2**63)}, [e1, e2, e3]),
    ):
        selected("entries", params, want)
    for value in (s1, s1.upper(), s1.replace("-", ""), "{" + s1 + "}", "urn:uuid:" + s1, "UrN:UuId:" + s1):
        selected("entries", {"source_id": value}, [e1, e2])
    for value in ("", "bad", "invalid", "ab-cd", "x" * 46):
        body = pair("entries", {"source_id": value}, 400, PLAIN)
        assert body.startswith(b"Failed to deserialize query string: source_id: UUID parsing failed: ")
        assert pair("entries", [("source_id", value), ("source_id", s1)], 400, PLAIN) == body

    for route, all_ids in (("sources", [s1, s2]), ("entries", [e1, e2, e3])):
        for limit in (0, -1, -(2**63), "0" * 80 + "1", "+1"):
            selected(route, {"limit": limit}, all_ids[:1])
        selected(route, {"limit": 2**63 - 1}, all_ids)
        selected(route, "ignored=x&ignored=y&limit=501", all_ids)
        fields = {"q": "", "enabled": "true", "limit": "1"}
        if route == "entries":
            fields.update(source_id=s1, source_lang="en", target_lang="zh", domain="x", offset="0")
        for name, first in fields.items():
            invalid(route, [(name, first), (name, "bad")], f"duplicate field `{name}`")
        for name in (("limit", "offset") if route == "entries" else ("limit",)):
            for value, reason in (("", "cannot parse integer from empty string"),
                                  ("bad", "invalid digit found in string"),
                                  (2**63, "number too large to fit in target type"),
                                  (-(2**63) - 1, "number too small to fit in target type")):
                invalid(route, [(name, value), (name, 1)], f"{name}: {reason}")
        invalid(route, "enabled=yes&limit=bad", "enabled: provided string was not `true` or `false`")
        invalid(route, "limit=bad&enabled=yes", "limit: invalid digit found in string")
        invalid(route, "limit=2&limit=bad", "duplicate field `limit`")
        invalid(route, "q=pcb&q=", "duplicate field `q`")
        for param in ("", "limit=bad"):
            pair(route, param, 401, auth={})
            pair(route, param, 401 if prefix else 403, auth={next(iter(headers)): "wrong"})
    pair("import-presets", status=401, auth={})
    print(f"PASS {prefix or 'service'}: {count} dictionary GET pairs; filters, order, errors, auth")


def bulk(f):
    # Keep this fixture disjoint from the small, explicitly ordered filter cases.
    f.sql("""WITH sources AS (
        INSERT INTO translation_dictionary_sources(id, name, slug, priority, updated_at)
        SELECT md5('source-' || n)::uuid, 'bulk-' || n, 'bulk-' || n, 10,
               '2026-02-01'::timestamptz + n * interval '1 second'
        FROM generate_series(1, 503) n RETURNING id, name, updated_at
    ) INSERT INTO translation_dictionary_entries(id, source_id, term, normalized_term, updated_at)
      SELECT md5(name)::uuid, id, name, name, updated_at FROM sources""")


def verify_bulk(ports, prefix, headers):
    for route, field in (("sources", "name"), ("entries", "term")):
        def page(params, count, first):
            path = prefix + BASE + route + "?q=bulk-" + params
            a, b = [request(port, path, headers, "GET") for port in ports]
            assert same(a, b) and a[:2] == (200, JSON), (path, a[:2], b[:2])
            assert [r[field] for r in a[2]] == [f"bulk-{n}" for n in range(first, first-count, -1)]

        page("", 100, 503)
        page("&limit=501", 500, 503)
        if route == "entries":
            page("&offset=500&limit=500", 3, 3)
            page("&offset=503", 0, 0)
    print(f"PASS {prefix or 'service'}: 6 pagination pairs at 503 sources and entries")


def main():
    with paired_readers("subtitle-service", TABLES, seed) as (f, api, service, ids, _):
        before = snapshot(f, TABLES)
        for ports, prefix, headers in ((api, "/api/v1", {API_HEADER: f.token}),
                                       (service, "", {SERVICE_HEADER: f.hmac})):
            verify(ports, prefix, headers, ids)
            assert snapshot(f, TABLES) == before
        bulk(f)
        before = snapshot(f, TABLES)
        for ports, prefix, headers in ((api, "/api/v1", {API_HEADER: f.token}),
                                       (service, "", {SERVICE_HEADER: f.hmac})):
            verify_bulk(ports, prefix, headers)
            assert snapshot(f, TABLES) == before
    print("PASS no changes to source, entry, usage, operation or event records")


if __name__ == "__main__":
    main()
