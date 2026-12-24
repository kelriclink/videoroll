# Dormant synthetic typed snapshot request materialization

Original `rust/src/subtitle_model_download_v1.rs::{Request,def_engine,
model_repository,segments,safe_embedding_name,enabled,snapshot_into,
embedding_snapshot}`, `subtitle_models_v1::name_is_valid`, and
`subtitle_embedding_v1::{DownloadRequest,default_model,download_model}`.
Whisper frontend `SettingsASRPage.tsx` and embedding frontend
`api/translate.ts` pass model, optional name, revision/force and (embedding)
root selection. Current C `subtitle_model_download_test.c` validates the
Whisper pre-filesystem prefix but intentionally never materializes valid
names, and does not implement embedding wrapper. Existing manifest ledger
and virtual finalization are later stages. This test-only typed tuple
(`repo`, `name`, `revision`, `force`) stops before first filesystem call.
No real config/root/path resolution, actual environment, URL/transport,
model/download/files/credentials/DB or route.

Typed Request default engine cuda-whisper; wrapper forces exact literal
embedding and default model BAAI/bge-small-zh-v1.5, prior config/root
selection success injected only (no actual config/path value transferred).
Direct model required, force default false, name/revision optional; typed
premise excludes raw serde extraction/rejections. Injected write gate
exact true|1, early gate before business validation. Repository mapping
uses trimmed lowercase engine (ASCII qualified here) and trimmed
case-sensitive model, aliases identical to original table; custom default
name replaces slash with double hyphen. Name option skips **exact empty**
before trim; raw engine literal `embedding` selects sanitizer, even though
normalized engine may instead equal embedding. ASCII sanitizer expands
slash/backslash to double hyphen before taking 96 characters, maps other
nonalnum/non-._- to hyphen, rejects dot/dotdot, blank raw name. Conservative
hold any non-ASCII sanitizer specimen (Unicode versions/alphanumeric not
qualified), while original UTF8 repo/revision valid non-ASCII preserved
with qualified ASCII name. Non-embedding original ASCII 1..64 initial
alnum rule. Revision empty/missing -> main, no trim, <=256 bytes, Cc
controls and empty/dot/dotdot slash components; backslash allowed.
Repo <=4096 bytes, <=50 components same validation plus no backslash,
then separate <=2 ID check. All errors original precedence in subset.

Bounds: synthetic typed input span <=8192 bytes at reached stage,
unsupported engine echo only bounded safe ASCII token <=64 chars;
unsupported/non-ASCII uncertain engine held. UTF8 valid typed premise;
name materialization is a bounded string only, not actual filename/path
creation, repo/revision returned only as fictional strings, no endpoint
or transport. Ready status0 is internal tuple, not HTTP success or
actual model name installation receipt. No live linkage or registry
promotion. Existing preflight untouched.

Rust fixture extracts exact original alias mapping, name rule, sanitizer,
segment validation, gate and complete pre-filesystem prefix with synthetic
gate and typed defaults/wrapper injection. Positive known aliases, custom
repo/default names, wrapper/raw engine difference, case, whitespace,
ASCII punctuation/slash/backslash and 96 truncation, UTF8 repo/revision,
force; negative gate/name/revision/repo order and caps. No actual I/O or
model operations. Run `VIDEOROLL_SERDE_JSON_RLIB=<compatible> python3 -B
backend/c/tests/snapshot_request_tuple_differential.py <binary>`.
