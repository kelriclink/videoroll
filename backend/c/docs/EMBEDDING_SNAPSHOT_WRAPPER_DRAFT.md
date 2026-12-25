# B138 shared embedding snapshot admission (source only)

Exact B131 ab631b4d staging and B112 3e25a859 typed URL controller;
B109 227370af parser/ledger applied unchanged first as 395ef6c0.
B138 factors B109's existing typed extractor into opaque request plus
materialization after config; synthetic B109 retains its own gate and
unchanged downstream virtual state. No fixture-only authority reused
in the new actual wrapper.

Rust subtitle_embedding_v1::download_model: typed DownloadRequest
(default BAAI/bge-small-zh-v1.5), load subtitle.translate effective
settings, choose supplied nonblank model_dir then config then
/models/embeddings; original spelling preserved. Then common
snapshot_into write gate, model repository/name/revision/force
mapping; use existing B109 tuple + B112 canonical HF plan URL generation.
No arbitrary supplied write root: selected root must exactly equal an
independently approved canonical absolute root, ordinary components
(no NUL/dot/dotdot/empty/backslash/control); aliases/alternate paths
held rather than granting request write authority. Staging callback
must separately confirm actual root descriptor + exact config generation,
root/name exclusive writer lock and all B131 ownership conditions.
Embedding plan carries explicit root domain and root text, never silently
uses Whisper root. Standalone staging embedding branch requires second
hard-off macro. No HTTP route or macro enabled by any target.

Wrapper typed parse before actual config callback, write gate after
config/root selection. Recheck real env write gate in shared stage.
Future config callback must return malloc-owned bounded exact effective
root bytes and approved root string from trusted config/operator, bind
same generation to operator lock, not trust request, and honor deadline;
own distinct output strings and retain its own evidence copies. Retained
staging transaction must not borrow plan or callback argument storage.
no actual callback implementation/DB read supplied. Successful
staging result only after exact promotion, inspect and unlocked;
project name/path/size DTO using approved lexical root. On allocation
error after install do not roll back. Ownership uncertainty returned to
operator intact, including unknown token NULL; no retry or fake success.
B131/B107/B113 common owner lock proof, raw/auth ingress, actual config
DB and credential/transport/redirect/filesystem qualification, larger
manifest/size/chunk limits, exotic serde/path semantics still held.
No files, network, provider/model/process/DB calls, test, build,
production or inventory status change.
