#!/usr/bin/env python3
"""Generate the frozen *Rust* source-audit report, never C coverage.

The four upstream inputs are pinned to the reviewed revision. A source change
requires review of parity.rs::report and regeneration, not a silent refresh.
"""
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
PIN = {
    "rust/src/parity.rs": "ef04938535b6641cc95e3d74df4aab77f99d2386fa4eb8b30e2cfbc5c9bc4044",
    "rust/docs/LEGACY_ROUTE_CATALOG.json": "17bbd921be3c22a756d1b96a55ecf91c8f9e757bca4fbac75c38d3d016d3f8a6",
    "rust/docs/FRONTEND_API_REFERENCES.json": "69c19c8803c63f2da37ee4fd9360e1074df37f47cea08814bf72851ec4d6b44c",
    "rust/docs/CONTRACT_MATRIX.json": "da9940419afa960e61c5f3dd3770474e6485c1ecfe61d1efc7678415c2c989c2",
}


def source(path):
    raw = (ROOT / path).read_bytes()
    if hashlib.sha256(raw).hexdigest() != PIN[path]:
        raise SystemExit(f"unreviewed Rust parity source: {path}")
    return raw.decode("utf-8")


def pairs(text, name):
    m = re.search(r"const " + name + r"\s*:\s*&\[\(&str,\s*&str\)\]\s*=\s*&\[(.*?)\];", text, re.S)
    if not m:
        raise SystemExit(f"missing original adapter table {name}")
    # Rustfmt can insert a trailing comma inside a multiline pair.
    return re.findall(r'\(\s*"([A-Z]+)"\s*,\s*"([^"]+)"\s*,?\s*\)', m[1])


def string_field(row, key, default):
    value = row.get(key) if isinstance(row, dict) else None
    return value if isinstance(value, str) else default


def main():
    rust = source("rust/src/parity.rs")
    legacy = json.loads(source("rust/docs/LEGACY_ROUTE_CATALOG.json"))["routes"]
    usages = json.loads(source("rust/docs/FRONTEND_API_REFERENCES.json"))["references"]
    matrix = json.loads(source("rust/docs/CONTRACT_MATRIX.json"))
    if not isinstance(legacy, list) or not isinstance(usages, list):
        raise SystemExit("missing original audit arrays")
    v1 = pairs(rust, "V1_ADAPTERS")
    egress = pairs(rust, "STANDALONE_EGRESS_ADAPTERS")
    sau = pairs(rust, "STANDALONE_SAU_ADAPTERS")
    health_match = re.search(r"const STANDALONE_HEALTH_SERVICES\s*:\s*&\[&str\]\s*=\s*&\[(.*?)\];", rust, re.S)
    if not health_match:
        raise SystemExit("missing standalone health services")
    health = re.findall(r'"([^"]+)"', health_match[1])
    bili = {
        ("GET", "/bilibili/publish/settings"), ("PUT", "/bilibili/publish/settings"),
        ("GET", "/bilibili/auth/settings"), ("PUT", "/bilibili/auth/settings"),
        ("GET", "/bilibili/auth/me"), ("GET", "/bilibili/archive/types"),
        ("POST", "/bilibili/archive/type/recommend"),
        ("GET", "/bilibili/publish/jobs/{job_id}"), ("POST", "/bilibili/publish"),
    }
    services = defaultdict(lambda: [0, 0])
    mapped = []
    for row in legacy:
        service = string_field(row, "service", "unknown")
        method = string_field(row, "method", "")
        path = string_field(row, "path", "")
        pair = (method, path)
        adapter = (
            service == "orchestrator_api"
            or service == "youtube_ingest" and path.startswith("/youtube/")
            or service == "subtitle_service" and path.startswith("/subtitle/")
            or service == "bilibili_publisher" and pair in bili
        ) and pair in v1
        adapter = (adapter or service == "egress_gateway" and pair in egress
                   or service == "social_publisher" and pair in sau
                   or service in health and pair == ("GET", "/health"))
        services[service][0] += 1
        if adapter:
            services[service][1] += 1
            mapped.append(dict(service=service, method=method, path=path, state="native_adapter_partial"))
    breakdown = [dict(service=s, declared_routes=n, native_adapters=a,
                      requires_contract_verification=max(0, n-a))
                 for s, (n, a) in sorted(services.items())]
    # Replicate the original parity.rs unit-test source invariants, checked
    # only as generation prerequisites (not runtime verification).
    if (len(legacy) != matrix["legacy_declarations"] or len(usages) != matrix["frontend_reference_text_occurrences"]
        or len(mapped) != len(v1)+len(egress)+len(sau)+len(health)
        or len(mapped) != matrix["native_v1_partial"] or matrix["fully_verified"] != 0):
        raise SystemExit("original Rust audit matrix mismatch")
    body = dict(legacy_route_declarations=len(legacy), frontend_url_references=len(usages),
                native_v1_adapters=len(mapped), fully_verified_legacy_routes=0,
                all_features_migrated=False, services=breakdown, native_adapters=mapped,
                warnings=[
                    "Runtime introspection and external service endpoints require separate contract checks",
                    "V1 adapter status means a native handler exists, NOT full behavioral equivalence",
                    "The full original React UI remains experimental and is NOT enabled in production",
                ])
    raw = json.dumps(body, ensure_ascii=True, sort_keys=True, separators=(",", ":"))
    # Separate literals avoid relying on compiler limits for concatenating a
    # single long C string. ASCII JSON bytes are serialized as C escapes.
    chunks = [raw[i:i+512] for i in range(0, len(raw), 512)]
    output = ["/* Generated frozen Rust metadata; not C parity evidence. */",
              *[f"/* SHA256 {digest} {name} */" for name, digest in PIN.items()],
              f"#define VR_RUST_PARITY_LENGTH {len(raw)}U",
              "static const char *const vr_rust_parity_fragments[] = {"]
    output.extend("    " + json.dumps(chunk, ensure_ascii=True) + "," for chunk in chunks)
    output.extend(["};", ""])
    path = ROOT / "backend/c/src/services/v2_parity_metadata_generated.inc"
    path.write_text("\n".join(output), encoding="ascii")


if __name__ == "__main__":
    main()
