# Whisper and embedding model deletion rejection preflight (partial)

Source-first comparison:

- `rust/src/subtitle_models_v1::{remove_model,name_is_valid,model_dir,router}`:
  Path<String> extractor, Unicode trim and name validation FIRST (ASCII
  1–64 bytes, first ASCII alnum, all [A-Za-z0-9._-]). Invalid name -> 400
  "invalid model name" even if writes disabled. It then obtains model_dir
  and checks opt-in (only 1 or true). Disabled -> 409 "V1 model deletion
  disabled". Following operations canonicalize, stat, real-directory
  checks, remove_dir_all, deleted:true; none of these are migrated.
- `rust/src/subtitle_embedding_v1::{delete_model,writes_enabled,config,directory,router}`:
  same name predicate but gate FIRST (409 "V1 embedding model deletion
  disabled"), then invalid name detail includes allowed regex and 64 chars.
  Following config/root/stat/canonical path and remove_dir_all (missing
  candidate idempotent deleted:true) are not migrated. No fake deletion.
- Frontend `src/web/src/pages/SettingsASRPage.tsx` DELETE with encoded name;
  original source route catalogs and existing C browser/HMAC wildcard
  allowlists already include these DELETE paths.

Only actual existing DELETE handler IDs and already-matched ordinary path
segments are dispatched after existing auth. Pure length-aware helper
validates UTF8, Unicode trim, ASCII name, exact gate/name order; reads only
the existing opt-in gate. No model_dir env/config call, FS, stat, path
resolution, network, database, or file mutation. Valid enabled operations
hold501, never report deleted:true. Nonordinary/uncertain segment (decoded
percent/question, slash, invalid UTF8, NUL/missing) also hold501 defensively.
No decoding/normalization, raw ingress, route matcher, or allow-list changes;
encoded aliases and Axum extractor transport are not qualified. Bounded
pure segment check runs on the already bounded HTTP path; no blocking I/O.

Actual dual-entry fixture:
```sh
python3 -B -u backend/c/tests/subtitle_model_delete_preflight_differential.py
```
Disposable PG18 and synthetic temp model trees/canary files plus stored
embedding path. Both gate values and browser/HMAC roles: invalid ordinary
names, valid-disabled pairs and enabled valid C-only holds. Every original
Rust DELETE is pre-screened with C exact expected safe status + source
validation; no enabled eligible Rust request. Canary trees inode/content
fingerprints and private DB unchanged, auth/missing/wrong credentials.
No encoded aliases tested, no production access. Both routes remain
inventory_only and are marked partial only after actual differential and
independent review, not implemented or contract_verified.
