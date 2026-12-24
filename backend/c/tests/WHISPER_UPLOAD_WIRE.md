# Dormant Whisper upload wire-accounting fixture

Original source `rust/src/subtitle_model_upload_v1.rs::upload` and
`subtitle_models_v1.rs::name_is_valid`, `error.rs::IntoResponse`, original
route with Axum DefaultBodyLimit disabled. Frontend
`src/web/src/pages/SettingsASRPage.tsx` selects a single `.zip`, passes
trimmed name query and FormData `file`; C route currently not_started,
only appears on wildcard mutation allow-list. This fixture operates after
already-decoded typed query/first field; does not parse raw HTTP or
multipart, replace ingress admission, or claim upload/download success.

The original name trim and exact ASCII 1..64 bytes first-alnum grammar
precedes the exact true/1 write gate; first parsed field error/absent/name
must file, filename case-insensitive ASCII `.zip` suffix only. Root
create, destination try_exists, temporary create_new are injected
fictional results in original order. Each chunk parser failure precedes
checked u64 total-add and the strict >20GiB size limit (overflow and
ordinary cap different original 413 detail); the cap precedes write_all.
Flush then sync_all must succeed before extraction. The synthetic positive
receipt **only means ready for extraction**, with status 0 (not HTTP).
Actual extraction, destination publication, final filesystem dir_bytes,
cleanup of temporary files, and any asynchronous cancellation/real I/O
semantics remain excluded. B39 ZIP fixture separately covers native
archive parsing and bounded inert synthetic extraction; never combined
here, never actual files, model or production use.

C `vr_whisper_upload_wire` takes typed virtual metadata and chunk outcomes
(length only, never data allocation proportional to length), returns
internal ready state, original business error status/detail, normalized
name and completed virtual successful writes/bytes and attempted virtual
root/dest/open/flush/sync flags for precedence tests. Partial actual
write_all progress is unknown and not claimed. Synthetic text cap 4096
bytes, reached chunk sequence cap 65536 events, explicit fixture holds
(status 0 non-ready), lengths may contain NUL as typed strings; no real
filepath built or filename used for I/O. Valid Rust string specimens
only (source UTF8/typed upstream prerequisite). No host, actual files,
credentials, provider, network, live mutation, route or registry change.
Standalone test target only, no live process links.

Rust oracle extracts original name rule, gate, first-field admission,
root/dest checks, chunk loop and flush/sync progression; substitutes
only source/environment/IO with controlled virtual outcomes and the
actual error status/detail from original mapping. Tests positive wire
completion, boundary exactly20GiB/over/overflow, zero chunks and empty
chunk, malformed first/late chunks, precedence before write, failed root,
dest/open/write/flush/sync and non-reached invalid specimens. Simulated
u64 sizes deliberately exceed actual possible memory to prove arithmetic
without allocating body bytes. No actual multipart or filesystem receipt.
Run `VIDEOROLL_SERDE_JSON_RLIB=<compatible> python3 -B
backend/c/tests/whisper_upload_wire_differential.py <test-binary>`.
