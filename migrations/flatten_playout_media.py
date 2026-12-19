"""Flatten legacy ffplayout VideoRoll/task-id/video files without breaking playlists.

Dry-run by default. The original file is retained, so historical playlists
continue resolving their former absolute media paths. New files are hardlinks
where supported; no re-encoding or bulk video copying is needed.
"""
from __future__ import annotations

import argparse
import errno
import hashlib
import os
import shutil
import tempfile
import uuid
from pathlib import Path, PurePosixPath
from sqlalchemy.orm import Session
from vr_schema.models import AppSetting, PlayoutAssetLink
from vr_schema.session import get_configured_database_url, get_sessionmaker

PLAYOUT_MEDIA_DIRECTORY = "VideoRoll"


def _safe_media_filename(title: str, storage_key: str, asset_id: uuid.UUID) -> str:
    """A readable single-level name; no directories or platform-specific control chars."""
    extension = PurePosixPath(storage_key).suffix.lower()
    if extension not in {".mp4", ".mkv", ".webm", ".mov", ".m4v"}:
        extension = ".mp4"
    value = str(title or "").strip() or PurePosixPath(storage_key).stem
    name = "".join("_" if c in set("/\\:*?\"<>|") or ord(c) < 32 else c for c in value)
    name = " ".join(name.split()).strip(" .")
    if not name or name.upper() in {"CON", "PRN", "AUX", "NUL", *(f"COM{i}" for i in range(1, 10)), *(f"LPT{i}" for i in range(1, 10))}:
        name = f"视频-{asset_id.hex[:8]}"
    # Preserve UTF-8 boundaries; keep under typical filename length limits.
    while len((name + extension).encode("utf-8")) > 180:
        name = name[:-1].rstrip(" .")
    return name + extension


def _relative_media_path(filename: str) -> str:
    return (PurePosixPath(PLAYOUT_MEDIA_DIRECTORY) / filename).as_posix()


def _choose_media_path(db: Session, root: Path, filename: str, asset_id: uuid.UUID, checksum: str, source: Path) -> str:
    """Keep the Chinese title when free; deterministically suffix collisions."""
    stem, extension = Path(filename).stem, Path(filename).suffix
    candidates = (filename, f"{stem[:110]}-{asset_id.hex[:8]}{extension}", f"{asset_id}{extension}")
    for candidate in candidates:
        relative = _relative_media_path(candidate)
        owned = db.query(PlayoutAssetLink.id).filter(PlayoutAssetLink.relative_media_path == relative).first()
        if owned:
            continue
        target = _resolve_media_path(root, relative)
        if not target.exists():
            return relative
        if target.is_file() and (_same_file(source, target) or _sha256_file(target) == checksum):
            return relative
    raise ValueError("cannot allocate a unique playout filename")


def _resolve_media_path(root: Path, relative_path: str) -> Path:
    raw = str(relative_path or "").strip()
    path = PurePosixPath(raw)
    if (
        not raw
        or path.is_absolute()
        or "\\" in raw
        or any(part in {"", ".", ".."} for part in path.parts)
    ):
        raise ValueError("stored playout path is invalid")

    resolved_root = root.expanduser().resolve()
    resolved = resolved_root.joinpath(*path.parts).resolve(strict=False)
    try:
        resolved.relative_to(resolved_root)
    except ValueError as exc:
        raise ValueError("stored playout path escapes media root") from exc
    return resolved


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _same_file(source: Path, destination: Path) -> bool:
    try:
        return os.path.samefile(source, destination)
    except (FileNotFoundError, OSError):
        return False


def _existing_destination_mode(source: Path, destination: Path, checksum: str) -> str | None:
    if not destination.exists():
        return None
    if not destination.is_file():
        raise ValueError("playout destination is not a file")
    if _same_file(source, destination):
        return "hardlink"
    if _sha256_file(destination) == checksum:
        return "copy"
    raise ValueError("playout destination already contains different content")


def _transfer(source: Path, destination: Path, checksum: str) -> str:
    existing_mode = _existing_destination_mode(source, destination, checksum)
    if existing_mode:
        return existing_mode

    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary_path: Path | None = None
    transfer_mode = "copy"
    try:
        with tempfile.NamedTemporaryFile(
            prefix=f".{destination.name}.",
            suffix=".partial",
            dir=destination.parent,
            delete=False,
        ) as temporary:
            temporary_path = Path(temporary.name)
        temporary_path.unlink()

        try:
            os.link(source, temporary_path)
            transfer_mode = "hardlink"
        except OSError:
            shutil.copy2(source, temporary_path)
            transfer_mode = "copy"
        # Publish without overwriting a conflicting file inserted concurrently.
        try:
            os.link(temporary_path, destination)
        except OSError as exc:
            if exc.errno == errno.EEXIST or destination.exists():
                raise ValueError("playout destination already exists") from exc
            # Filesystems without hardlinks: reserve the destination exclusively.
            # The source is a completed temporary copy in the same directory.
            created = False
            try:
                # Do not unlink an existing file if another importer wins the
                # exclusive-create race before we open the destination.
                with destination.open("xb") as writable:
                    created = True
                    with temporary_path.open("rb") as readable:
                        shutil.copyfileobj(readable, writable, 8 * 1024 * 1024)
            except Exception:
                if created:
                    destination.unlink(missing_ok=True)
                raise
        temporary_path.unlink()
        temporary_path = None
        return transfer_mode
    finally:
        if temporary_path is not None:
            temporary_path.unlink(missing_ok=True)


def flatten(*, execute: bool = False) -> dict[str, int]:
    root = Path(os.environ.get("PLAYOUT_MEDIA_ROOT", "/storage/playout-media"))
    counts = {"reviewed": 0, "flattened": 0, "already_flat": 0, "missing": 0, "errors": 0}
    factory = get_sessionmaker(get_configured_database_url())
    with factory() as db:
        identifiers = [row.id for row in db.query(PlayoutAssetLink.id).all()]
    for item_id in identifiers:
        with factory() as db:
            link = db.get(PlayoutAssetLink, item_id)
            if link is None:
                continue
            counts["reviewed"] += 1
            if len(Path(link.relative_media_path).parts) == 2:
                counts["already_flat"] += 1
                continue
            old = _resolve_media_path(root, link.relative_media_path)
            if not old.is_file():
                counts["missing"] += 1
                continue
            row = db.get(AppSetting, f"task.title.{link.task_id}")
            titles = row.value_json if row and isinstance(row.value_json, dict) else {}
            title = next((v.strip() for k in ("translated_title", "source_title")
                          if isinstance(v := titles.get(k), str) and v.strip()), "")
            filename = _safe_media_filename(title, old.name, link.asset_id)
            target = _choose_media_path(db, root, filename, link.asset_id, link.source_checksum, old)
            if not execute:
                print(f"DRY-RUN {link.asset_id}: {link.relative_media_path} -> {target}")
                counts["flattened"] += 1
                continue
            try:
                destination = _resolve_media_path(root, target)
                _transfer(old, destination, link.source_checksum)
                link.relative_media_path = target
                db.add(link)
                db.commit()
                # Old file is deliberately not deleted. Live playlists may still
                # refer to the exact old path; hardlinks preserve both safely.
                print(f"MIGRATED {link.asset_id}: {target}")
                counts["flattened"] += 1
            except Exception as exc:
                db.rollback()
                counts["errors"] += 1
                print(f"ERROR {link.asset_id}: {type(exc).__name__}: {exc}")
    return counts


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true", help="Apply verified hardlinks and update link paths")
    args = parser.parse_args()
    summary = flatten(execute=args.execute)
    print(summary)
    if summary["errors"]:
        raise SystemExit(1)
