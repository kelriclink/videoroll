#!/usr/bin/env python3
"""Snapshot configuration names and migration identities for the C port."""

from __future__ import annotations

import hashlib
import json
import pathlib
import re
import subprocess
from typing import Any


ROOT = pathlib.Path(__file__).resolve().parents[3]
OUT = pathlib.Path(__file__).resolve().parents[1] / "contracts"
ENV_KEY = re.compile(r"^\s*([A-Z][A-Z0-9_]*)\s*=", re.MULTILINE)
RUST_ENV_READ = re.compile(
    r"(?:std::)?env::(?:var|var_os)\(\s*\"([A-Z][A-Z0-9_]*)\""
)
PY_ENV_READS = (
    re.compile(r"os\.getenv\(\s*[\"']([^\"']+)"),
    re.compile(r"os\.environ\.get\(\s*[\"']([^\"']+)"),
    re.compile(r"os\.environ\[\s*[\"']([^\"']+)"),
)


def git_text(*args: str) -> str:
    return subprocess.check_output(["git", "-C", str(ROOT), *args], text=True)


def read_legacy_file(revision: str, path: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(ROOT), "show", f"{revision}:{path}"])


def prior_states(filename: str, key_field: str) -> dict[str, dict[str, Any]]:
    path = OUT / filename
    if not path.exists():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    return {row[key_field]: row for row in data.get("entries", [])}


def main() -> int:
    head = git_text("rev-parse", "--short", "HEAD").strip()
    legacy_revision = "89ef85b"

    legacy_env_bytes = read_legacy_file(legacy_revision, ".env.example")
    legacy_env = legacy_env_bytes.decode("utf-8", "replace")
    legacy_example_keys = set(ENV_KEY.findall(legacy_env))

    legacy_grep = subprocess.run(
        [
            "git",
            "-C",
            str(ROOT),
            "grep",
            "-h",
            "-E",
            r"os\.getenv\(|os\.environ\[|os\.environ\.get\(",
            legacy_revision,
            "--",
            "src/videoroll",
        ],
        check=False,
        capture_output=True,
        text=True,
    )
    legacy_source = legacy_grep.stdout
    legacy_read_keys: set[str] = set()
    for pattern in PY_ENV_READS:
        legacy_read_keys.update(pattern.findall(legacy_source))

    rust_source_keys: set[str] = set()
    rust_src = ROOT / "rust/src"
    if rust_src.is_dir():
        for path in rust_src.rglob("*.rs"):
            rust_source_keys.update(RUST_ENV_READ.findall(path.read_text(encoding="utf-8", errors="ignore")))

    active_template = (ROOT / "deploy/rust-native/videoroll.env.example").read_text(encoding="utf-8")
    template_active = set(ENV_KEY.findall(active_template))
    template_documented = set(
        re.findall(r"^\s*#?\s*([A-Z][A-Z0-9_]*)\s*=", active_template, re.MULTILINE)
    )

    previous = prior_states("config_variables.json", "name")
    names = sorted(legacy_example_keys | legacy_read_keys | rust_source_keys | template_documented)
    entries = []
    for name in names:
        old = previous.get(name, {})
        entries.append(
            {
                "name": name,
                "legacy_env_example": name in legacy_example_keys,
                "legacy_python_source_read": name in legacy_read_keys,
                "rust_source_read": name in rust_source_keys,
                "rust_template_active": name in template_active,
                "rust_template_documented": name in template_documented,
                "c_migration_action": old.get("c_migration_action", "unclassified"),
            }
        )

    OUT.mkdir(parents=True, exist_ok=True)
    config_doc = {
        "schema_version": 1,
        "head_revision": head,
        "legacy_revision": legacy_revision,
        "note": "Names only; sample values and credentials are intentionally omitted. Classify each name before implementing config compatibility.",
        "counts": {
            "legacy_env_example": len(legacy_example_keys),
            "legacy_python_source_read": len(legacy_read_keys),
            "rust_source_read": len(rust_source_keys),
            "rust_template_active": len(template_active),
            "rust_template_documented": len(template_documented),
        },
        "entries": entries,
    }
    (OUT / "config_variables.json").write_text(
        json.dumps(config_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )

    migration_previous = prior_states("db_migrations.json", "path")
    migrations = []
    for group, base in (
        ("alembic", ROOT / "migrations/versions"),
        ("sqlx", ROOT / "migrations/sql"),
    ):
        for path in sorted(base.glob("*.py" if group == "alembic" else "*.sql")):
            relative = path.relative_to(ROOT).as_posix()
            old = migration_previous.get(relative, {})
            migrations.append(
                {
                    "group": group,
                    "path": relative,
                    "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
                    "c_migration_state": old.get("c_migration_state", "not_started"),
                }
            )

    migration_doc = {
        "schema_version": 1,
        "head_revision": head,
        "note": "Immutable source identity snapshot. The C service must use the existing schema and preserve migration history; no migration is executed by this generator.",
        "counts": {
            "alembic": sum(row["group"] == "alembic" for row in migrations),
            "sqlx": sum(row["group"] == "sqlx" for row in migrations),
        },
        "entries": migrations,
    }
    (OUT / "db_migrations.json").write_text(
        json.dumps(migration_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )

    print(
        f"config keys: {len(names)}; legacy template: {len(legacy_example_keys)}; "
        f"Rust source reads: {len(rust_source_keys)}; migrations: {len(migrations)}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
