# B167 typed model download route-to-controller source

Base B155 3db8bc33 actual snapshot operator, B138 typed embedding wrapper,
B112 typed Whisper URL projection. New worker entrypoint is unregistered
and hard false (private authority absent) before inputs/env/DB/FS, even
if experimental macros manually enabled. B155/B131 hard-false remain.
No normal server route, actual settings read, credentials, provider,
network, FS, model/process, build/test or API status.

Rust subtitle_model_download_v1 snapshot: typed JSON, write gate and
root/probe/force before loading subtitle.asr proxy, then HF URL/token,
manifest and file stream. Embedding subtitle_embedding_v1 typed
DownloadRequest precedes subtitle.translate effective root selection even
if write gate disabled; same snapshot handler thereafter. Reuse B109/
B138 typed parser/root selection and B112 typed Whisper preflight with
plain/JSON error format preserved, actual B155 config/root/owner and
staging execution, name/path/actual size DTO only after confirmed
success. Installed model never rolled back on receipt failure.

Actual private projected SQL read-only transaction and bounded
trylock lane (3s statement timeout, cancellation/deadline checks between
calls; no hard interrupt of blocking pool/DB calls). Reuse persisted
JSONB envelope qualification from existing translate settings adapter.
Only effective embedding model root string (default/blank handled by
existing selector) or direct proxy-blank boolean from subtitle.asr,
never raw settings/catalog/proxy URL or credentials. SQL checks exact
Rust Unicode whitespace set; nonstring defaults empty, oversized/
extreme envelope or nested object/array field held; configured nonblank proxy held (no direct bypass).
No SQL parameters from request. Config lane released before filesystem/
network; independently qualified immutable config generation/active-use
owner domain still required, no actual registration or long DB lock.

B155 no longer accepts caller token bytes. Actual proxy check and
HF_TOKEN env selection after root lock/probe/force rejection, prior to
manifest only. Owner must authorize scoped env access independent of
request; first HF_TOKEN if present, otherwise HUGGING_FACE_HUB_TOKEN.
Empty/nonASCII/invalid/oversized token held, never silently fallback to
another account; no token if both absent. Test HF registry override
always held. Token copied into transaction only during runtime manifest
admission, wiped on completion/retention; B147 pinned official origin
and redirect stripping retained. Nonblank proxy, DB/credential holds
reported as local held/error, not fabricated upstream failure. No
credential text in errors. Actual provider/transport/proxy/config epoch
and raw gateway auth/worker wiring remain held. Result zero-initialized,
retained promoted-evidence or response-owned object cannot be overwritten.
NULL/overbound SQL projection held; uncertain lane unlock poisons
owner domain (unknown-null result before lock or retained transaction
after lock), no retry.
