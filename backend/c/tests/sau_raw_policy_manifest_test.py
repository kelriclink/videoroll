"""Offline manifest shape/classification fixture; no listener or authorization."""
import json
import re
from pathlib import Path

MANIFEST = Path(__file__).with_name("sau_raw_policy_manifest.json")
UUID = re.compile(rb"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
MAX_TARGET = 8192  # fixture bound, not a claim of Rust/transport parity


def classify(manifest, method, target):
    """Return matched reviewed row and opaque raw query, or None.

    Recognition does not authorize requests, irrespective of disposition.
    Target is a byte vector, not a URI recovered from normalized transport.
    """
    if not isinstance(target, bytes) or not 1 <= len(target) <= MAX_TARGET:
        return None
    if any(c <= 0x20 or c >= 0x7f for c in target) or b"#" in target:
        return None
    path, separator, query = target.partition(b"?")
    if not path.startswith(b"/") or path.startswith(b"//"):
        return None
    parts = path[1:].split(b"/")
    if any(not p or p in (b".", b"..") for p in parts):
        return None
    platforms = tuple(p.encode("ascii") for p in manifest["platforms"])
    matches = []
    for row in manifest["rows"]:
        verb, template, _auth, _disposition = row
        if verb != method:
            continue
        pattern = template.encode("ascii")[1:].split(b"/")
        if len(pattern) != len(parts):
            continue
        if all(
            part in platforms if token == b"{platform}"
            else UUID.fullmatch(part) is not None if token == b"{uuid}"
            else part == token
            for token, part in zip(pattern, parts)
        ):
            matches.append(tuple(row))
    if len(matches) != 1:
        return None
    return matches[0], query if separator else None


def main():
    if not __debug__:
        raise RuntimeError("assertions must be enabled")
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    assert manifest["role"] == "social_publisher"
    assert manifest["purpose"] == "offline_review_only"
    assert manifest["platforms"] == ["douyin", "xiaohongshu", "kuaishou"]
    expected = [
        ("GET", "/health", "public", "read_candidate"),
        ("HEAD", "/health", "public", "read_candidate"),
        ("GET", "/accounts", "service_token", "read_candidate"),
        ("HEAD", "/accounts", "service_token", "read_candidate"),
        ("POST", "/accounts/{platform}", "service_token", "held"),
        ("DELETE", "/accounts/{uuid}", "service_token", "held"),
        ("POST", "/accounts/{uuid}/check", "service_token", "disabled"),
        ("POST", "/sau/{platform}/publish", "service_token", "held"),
        ("POST", "/login-sessions/{platform}", "service_token", "held"),
        ("GET", "/login-sessions/{uuid}", "service_token", "read_candidate"),
        ("HEAD", "/login-sessions/{uuid}", "service_token", "read_candidate"),
        ("DELETE", "/login-sessions/{uuid}", "service_token", "held"),
    ]
    assert [tuple(row) for row in manifest["rows"]] == expected
    uuid = b"01234567-89ab-cdef-0123-456789abcdef"
    count = 0
    for row in expected:
        verb, template, _, _ = row
        values = [p.encode("ascii") for p in manifest["platforms"]] if "{platform}" in template else [b""]
        for value in values:
            path = template.encode("ascii").replace(b"{uuid}", uuid).replace(b"{platform}", value)
            for suffix, query in [(b"", None), (b"?", b""), (b"?q=%2F%3f?x", b"q=%2F%3f?x")]:
                assert classify(manifest, verb, path + suffix) == (row, query)
                count += 1
    rejected = [
        ("POST", b"/health"), ("OPTIONS", b"/health"), ("get", b"/health"),
        ("GET", b"*"), ("CONNECT", b"host:443"), ("GET", b"https://host/health"),
        ("GET", b""), ("GET", b"/"), ("GET", b"/api/v1/health"),
        ("GET", b"/api/auth/health"), ("GET", b"/render-workers/v1/health"),
        ("GET", b"/health/"), ("GET", b"//health"), ("GET", b"/./health"),
        ("GET", b"/a/../health"), ("GET", b"/%68ealth"), ("GET", b"/health%3fq"),
        ("GET", b"/health#x"), ("GET", b"/health?x#y"),
        ("GET", b"/health?x y"), ("GET", b"/health?x\x00"),
        ("GET", b"/health?\r\n"), ("GET", b"/health?\xff"),
        ("GET", b"/health?" + b"a" * MAX_TARGET),
        ("GET", b"/accounts/" + uuid), ("POST", b"/accounts/" + uuid),
        ("DELETE", b"/accounts/douyin"), ("POST", b"/accounts/bilibili"),
        ("POST", b"/accounts/douyin/check"), ("POST", b"/accounts/" + uuid + b"/CHECK"),
        ("GET", b"/login-sessions/douyin"), ("POST", b"/login-sessions/" + uuid),
        ("DELETE", b"/login-sessions/" + uuid.upper()),
        ("DELETE", b"/login-sessions/" + uuid.replace(b"-", b"")),
        ("DELETE", b"/login-sessions/%30" + uuid[1:]),
        ("DELETE", b"/login-sessions/" + uuid + b"/extra"),
        ("DELETE", b"/login-sessions%2f" + uuid),
        ("POST", b"/sau/bilibili/publish"), ("POST", b"/sau/Douyin/publish"),
        ("POST", b"/sau/douyin%2f/publish"), ("GET", b"/sau/douyin/publish"),
        ("GET", b"/unknown"), ("GET", b"/health\\"),
    ]
    for verb, target in rejected:
        assert classify(manifest, verb, target) is None
        count += 1
    # Ambiguous policy entries are not a route match.
    duplicate = dict(manifest, rows=manifest["rows"] + [manifest["rows"][0]])
    assert classify(duplicate, "GET", b"/health") is None
    count += 1
    print(f"PASS offline SAU manifest shape/classification {count} byte vectors; no authorization")


if __name__ == "__main__":
    main()
