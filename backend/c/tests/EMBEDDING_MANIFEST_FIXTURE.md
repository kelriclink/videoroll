# Dormant synthetic Embedding snapshot manifest/stream ledger

Original V1 source: subtitle_embedding_v1::{DownloadRequest,download_model,
directory,config} delegates to subtitle_model_download_v1::embedding_snapshot
and snapshot_into. Frontend api/translate.ts::downloadEmbeddingModel and
useSettingsTranslateController.ts::downloadEmbeddingModel expect an actual
download receipt after transport and staging. Existing C
subtitle_model_download_test.c is only Whisper request preflight and does
not implement the embedding route or model manifest/stream handling.

This offline fixture starts **after a successful synthetic manifest
response**. Original Manifest/Sibling typed Serde decode (siblings Vec,
rfilename String, optional u64 size), max 100000 entries, unknown
fields ignored, known duplicate rejected. The C fixture cap is smaller
(4096 entries, 2MiB each input and 127 nesting, 65536 synthetic chunks);
it holds larger inputs rather than claims actual original error.
Each path uses the exact Rust segments bounds (relative slash path,
<=4096 UTF-8 bytes, <=50 components, no empty/dot/dotdot/backslash/Cc
controls). C uses ICU General_Category control, accepts valid non-ASCII
paths, preserves original bytes. No path is opened, normalized to a real
filesystem, or interpreted as URL. Parser ignores unknown fields without
numeric conversion and checks known unsigned integer lexical range.

Original stream order: path validation, declared optional size checked
against previously received **actual** total (not sum of all declared
sizes), successful response then create_new in staging, each actual
chunk checked add (overflow first) then <=512GiB. Original does not
require declaration equal to actual bytes. The fixture assumes all
synthetic responses successful; no transport/HTTP/metadata validation,
actual staging, force replacement, deletion or sync. Virtual sorted
file set checks equal name, ancestor-file and descendant-file conflicts
under an ideal fresh tree, no real filesystem case-fold, path length,
permissions, symlink, mount or error behavior claimed. Synthetic chunk
integer lengths only, no allocation proportional to their values.
Output ordered internal file ledger and total bytes, never a live
download receipt (original final dir_bytes actually walks disk).
All errors withhold output. Cancellation checked before and between
processing, no actual I/O/credential/model/network/DB access. No
production linkage or registry/route change; embedding download remains
not_started. Shared Rust source is referenced only for embedding
accounting; no ASR caller change.

Differential test compiles original typed Manifest/Sibling, segments
and size constants plus exact original declaration and actual checked
add fragments; only actual chunk.len replaced by injected u64 length.
Virtual BTreeSet independently models collisions, explicit no actual
create_new, write, rename or delete. Covers exact ordered virtual
byte ledger and errors, optional/default/invalid typed fields, positional,
unknown ignored huge numeric, Unicode/control/relative path bounds,
actual vs declared size, 512GiB and u64 overflow with tiny input,
duplicate and prefix conflict, error order, conservative input and
chunk caps and cancellation. No actual model files or applications.

Test-only build/run:
    cmake --build backend/c/.deps/cmake-debug --target vr_embedding_manifest_fixture_test -j1
    export VIDEOROLL_SERDE_JSON_RLIB=/opt/videoroll/src/rust/target/release/deps/libserde_json-5a094ed4810eb5f1.rlib
    export VIDEOROLL_SERDE_RLIB=<compatible serde derive rlib>
    python3 -B -u backend/c/tests/embedding_manifest_fixture_differential.py backend/c/.deps/cmake-debug/vr_embedding_manifest_fixture_test
