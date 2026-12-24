# Whisper model download pre-filesystem admission (partial)

Source-first comparison: Rust `subtitle_model_download_v1::{Request,
def_engine,snapshot,snapshot_into,enabled,model_repository,safe_embedding_name,
segments,router}` and `subtitle_models_v1::{model_dir,name_is_valid}`.
The typed map has engine default "cuda-whisper", required model, optional
name/revision, force default false. The first four sequence positions are
required for a complete sequence (serde derive 1.0.229 applies missing
default only to engine and force; model/name/revision missing is a typed
error). Last force can be omitted. Unknown fields use IgnoredAny; known
duplicates reject before deserializing duplicate value. Wrong numeric
types parse numeric syntax first (root/known field overflow400, ordinary
finite422; near-f64 finite hold). Shared extractor syntax/data transport
matches status and MIME, not dynamic serde error detail or arbitrary mixed
syntax/type ordering.

After extraction Rust gets model_dir path and checks writes gate
(1/true only). Its pre-filesystem order is exact engine/model normalization,
repository aliases/default name, name, revision, repository segments and
max-two ID rule. The original raw engine literal equality to "embedding"
(not trim/lowercase result) selects `safe_embedding_name`. That sanitizer
maps every scalar to one character, replaces slash/backslash by two, takes
96 scalars; only blank input or exactly dot/dotdot output fails. These
cannot arise from another nonblank original value, so no filename is
materialized. Normal name validation uses original ASCII [A-Za-z0-9._-],
first ASCII alnum, <=64 bytes; custom default name replaces "/" with "--"
in the validation count, including first byte. Alias names/refs are
original exact strings and case-sensitive model IDs under normalized engine.
Revision uses raw (not trimmed) nonempty input or "main", max 256 bytes,
no Unicode control/empty/dot/dotdot segment. Repository <=4096 UTF8 bytes,
no backslash/control/empty/dot/dotdot, <=50 parts; then separate max-two
repo ID check. Revision backslashes/spaces remain accepted up to hold.

Only dynamic engine errors with bounded safe ASCII alnum/._- token are
returned (ASCII lowercase after original Unicode trim). Other engine
errors conservatively hold501, rather than echo arbitrary input or claim
Unicode-version parity. All requests reaching first possible filesystem
operation hold501. This service reads only the existing opt-in gate; it
does not access model_dir, settings, files, credentials, DB, URL resolution,
network, audio, or model artifacts. Existing browser/HMAC auth/MIME/body
cap, detached slots and ownership/cancel preserved; in-situ padded copy
scrubbed on release. 2MiB/524288 shape bounds; no raw ingress changes.

Original tests `contract_services_v5.py`, `python_rust_subtitle_render_diff.py`,
model_repository unit tests and frontend `SettingsASRPage.tsx` show the
original download contract. Embedding download variant deliberately not
included (reads config before this validation); no transport parity claimed.
Registry stays inventory_only and is marked partial only (not implemented
or contract_verified) after actual differential and independent source review.

Run actual dual-entry fixture:
```sh
python3 -B -u backend/c/tests/subtitle_model_download_preflight_differential.py
```
Disposable PG18, test-only numeric loopback HF trap, temp nonexistent model
root checked at every pair, no enabled eligible Rust call. Both gate values,
typed/sequence/default/ignored/duplicate/syntax, alias/name/revision/repo
precedence, raw engine literal branch and conservative holds. C-only501
for eligible and uncertain, no trap hits/DB changes/root creation.

Initial isolated fixture safety assertion (wc_job_omhoj1h-GpeylAu1) caught
a misclassified trailing-newline model: Rust trims it into an eligible
name, so private temp-root/trap safety evidence failed. No production
or real external path existed. Corrected retry uses internal newline
for invalid control, trailing newline as eligible C-only (or disabled
Rust), and pre-screens C error status before every enabled Rust pair.
All four gate/role combinations passed wc_job_UR36nKfGpab97k_p, with
20 typed + 9 syntax + 56 gate/error + 14 holds/gates per combination
and zero filesystem/trap/DB effects in the corrected run.
