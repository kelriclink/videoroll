# Standalone native SAU: remaining migration gates
This plan covers the original Rust standalone SAU service. The C listener
serves health, account listing and login session reads. Login cancellation,
recheck admission, login admission and publication admission have separate
opt-in paths.
`VIDEOROLL_C_SAU_EXTERNAL_LOGIN=true`, off by default, admits sessions on a
loopback or Unix listener with canonical ingress. It requires the existing
Rust login and checker workers on the same database and a matching
`SOCIAL_LOGIN_BROWSER_URL` if configured. The starting receipt confirms
transactional admission. Rust still owns browser execution and recovery.
`VIDEOROLL_C_SAU_EXTERNAL_PUBLISHER=true`, off by default, admits native
publish jobs via the existing database contract on a loopback or Unix listener.
The original Rust process still owns publication execution, browser access and
recovery. The legacy browser outbox remains unsupported. The separate API import
proxy uses `VIDEOROLL_C_SAU_IMPORT_PROXY=true`, off by default, to forward
canonical multipart requests to the configured SAU owner. Standalone import
can use `VIDEOROLL_C_SAU_NATIVE_IMPORT=true` with the external Rust checker for
the supported canonical JSON subset. Browser execution, unsupported number
formats and account deletion remain open. See the C README for restrictions.

## Source/behaviour and isolated acceptance map

| Original Rust path | Required behaviour before C activation | Required synthetic acceptance |
|---|---|---|
| `sau_account_native_v1.rs::disable_account/account_busy` | HMAC before UUID extraction; account row lock; reject other-platform/missing (404); lock protects concurrent submit, reject current check/publish/login (409); clear active/secret/state/message only, retain historical check/rotation timestamps and receipt | Port original `sau_account_native_v1_isolated.py` to random local PG; active/busy/missing/invalid IDs, concurrent disable idempotency, publication lock conflict, retained history; raw-path mutation admission required first |
| `sau_check_native_v1.rs::import_account/recheck/pending/enqueue/response` | Multipart limits; enabled gate; allowlist; exactly name/file, reject duplicate/unexpected/missing; name trim+ASCII validation; UTF-8 JSON <=1 MiB object, cookies array, origins array/default; name advisory lock then account row lock; avoid racing live login; queue operation without credentials; same queued import reuses pending ID, supersede old pending and rotate only if needed; recheck inactive/foreign/missing/busy refusal | Port `sau_check_native_v1_isolated.py`; dummy state only, exact rejection precedence, queued dedupe and concurrent import, snapshot before/after; no actual credential decryption or browser. Only after admission seam and mock runtime reviewed |
| `sau_check_native_v1.rs::Runtime::from_env/claim/recover/materialize/execute/finish/run` | Canonical cwd==cookie directory, exclusive 0600 nofollow lock, 1..600s deadline default120; account then operation lifecycle lock, processing lease, exclusive stale-cookie refusal; operation payload contains account ID only; crash expiry is error, explicit retry only; no automatic browser replay; file cleanup and process lifetime fenced | Private temp directory and entirely synthetic CLI with no network/browser; test independently disabled runtime, stale file/link, secret-free public/log/operation output, claim races, timeout process group, stale finish/recovery, cleanup; root must authorize before any process-runtime implementation |
| `sau_login_native_v1.rs::start/cancel/lock_name/ensure_not_logging_in` | Enabled start gate; normalize platform/name; global active session advisory lock+partial unique constraint; per-name lock and existing account snapshot, reject checking/queued/publishing conflict; pending cancel completed, processing canceling, terminal no change; exact DTO | Port `sau_login_native_v1_isolated.py` pending/start/cancel race, one open session, rotated account ownership, cancellation before claim, terminal/idempotent, no runtime calls; raw URI acceptance first |
| `sau_login_native_v1.rs::LoginConfig::from_env/claim/execute/finish/recover/tick` | Login requires checker; default900s, finite 1..3600, display and browser URL constraints; synthetic runtime only, stale cookie refusal, bounded cancellation, original snapshot CAS, enqueue checker only on valid completion, no interrupted replay | Pure validators now verified; remaining process stages need mock private network namespace and filesystem with no real account; test original stale/cancel/success/conflict/crash cases, no fixture secrets in DTO or operation; verify login real-time event via `sau_login_realtime_isolated.py` separately |
| `sau_publish_native_v1.rs::publish/normalize_meta/validate_ref/enqueue/read_receipt` | Runtime/outbox enabled gates; route/body/platform, IDs, own-task video/cover references, meta/platform options limits, force retry forbidden; native task owner+license check; account validity/lock and global login fence; batch membership/mixed ownership, old receipts reused, conditional copy/rebind, never duplicate ambiguous submission; atomic job/outbox/task transition | Port `sau_publish_native_v1_isolated.py` and `contract_sau_v8.py` using synthetic licensed task/asset/batch only; exact errors, duplicate concurrent requests preserve one job/outbox, compare prior receipt, rollback on enqueue failure; no actual publish or outbox dispatcher |
| `sau_worker_native_v1.rs::PublishConfig::from_env/claim/args/mark_started/execute/finalize/finish/recover` | Explicit shared storage root; 1..14400s deadline default3600; native excludes legacy outbox status; task + job + operation + event ownership/lease fence, verify media and credential generation before start; durable start marker before launch; never replay after possibly started; timeout/interruption unknown, reconcile external IDs without fabricated receipt | Port `sau_worker_native_v1_isolated.py` using isolated PG, synthetic process and no browser/network, fixed media fixture, lease/start/rotation/cancel/failure races, process group reaping; preservation of uncertain evidence, after-ack gap fenced, no duplicate external call |

The original `SauState::new` and `start_native_checker` couple checks, login,
publish and legacy outbox startup. C currently rejects exact true for those
flags because the respective runtime is not complete. Do not relax any flag
until that runtime's acceptance gates pass. Original `/accounts/{account_id}`
POST and `/login-sessions/{session_id}` POST interpret the dynamic segment as a
platform name, whereas DELETE/GET use UUIDs. Method-specific extraction matters.
Original tests containing fixed test URLs/ports are source references, not
safe direct runners: adapt to disposable DB, random local ports and mocked
runtime before execution. All mutations also require resolution of the known
libwebsockets pre-callback slash/dot normalization issue; a decoded identifier
must not reach a different action than the original raw Rust route would.

## Dormant deterministic policies

`sau_config_policy.c` implements only name and login configuration validation.
It takes values, not process environment; no IO except allocations, no DB,
no browser or secret handling. Rust name trim is Unicode White_Space followed
by 1..64 bytes of ASCII alnum/._- with leading alnum. Login timeout invalid
syntax falls back to 900; valid nonfinite/outside 1..3600 rejects; display
nonempty and no Cc characters; browser URL must start /social-login/, contain
no backslash or Cc. This mirrors the original lexical validation; it is NOT a
safe URL navigation authorization mechanism. E.g. /social-login/../x is
accepted by the original pure validator but this helper never navigates.
Caller must supply valid UTF-8 C text for config. Rust env invalid-Unicode
fallback, Duration nanosecond conversion and process/runtime constraints remain
separate integration requirements. The name function accepts an explicit byte
length and validates ASCII after Unicode trim.

`sau_config_policy_differential.py` compiles the exact original Rust name and
LoginConfig function excerpts with a minimal standalone test shim (no app,
DB, browser), then compares all C and Rust outputs on synthetic vectors.
The C policy is linked only to `vr_sau_config_policy_test`; no active handler
uses it and no route count changes. No credential decryption or account operations are implemented in this stage.



## Dormant import shape decision

`sau_import_policy.c` is a second standalone test-only helper. Source contract:
`rust/src/sau_check_native_v1.rs::canonical` is invoked by import and by the
login/check execution path. Raw size >1 MiB is rejected first; strict JSON
and UTF-8 validation precede root/type checks; root must be object; the
last occurrence of decoded `cookies` must be an array, and the last
`origins` must be an array or be absent. Absence is accepted here without
creating any string. A quote/escape-aware pre-scan bounds nesting to the
original serde_json default 127 open containers, root counted. yyjson
validates JSON without permissive flags; exact decoded byte lengths prevent
an embedded NUL key from becoming a recognized key. All contents remain
synthetic; the helper returns only decisions/error text, never the input,
canonical credentials, keys or values.

`sau_import_policy_differential.py` links the exact original Rust canonical
function to an explicitly supplied locally compiled compatible serde_json
rlib. The oracle executes only in a temporary process, and prints only
OK/error, discarding the resulting string. 135 synthetic original-Rust/C
vectors covered shape, duplicate-last, unknown keys, origins absence,
UTF-8/surrogate errors, JSON strict syntax, numeric boundaries, escaped
keys/NUL/quotes, nesting threshold and raw 1 MiB boundary. No real cookies,
account data, decryption, DB, credential storage, filesystem state or
network. Build target `vr_sau_import_policy_test` only; `nm` confirms
no helper symbols in the active server. Sanitizer-tested separately.
Canonical JSON byte ordering/number serialization and origins insertion for
dedupe, exact multipart extractor errors/body caps, credential-memory
zeroing and privilege boundaries, transactional account rotation,
runtime-enabled gate and all worker duties are still required before
activation. In particular this helper does not authorize reading any
real credential payload; the test-only parser does not promise secure
zeroization of parser allocations.


## Canonical equality subset used by opt-in import

Original import uses `format!("dbplain:v1:{}", canonical(...))` and, while
account row locked, compares the full stored string only for active queued
account plus a pending operation. Equal bytes alone never authorize reuse
or mutation. Rust serde_json Value serializes nested objects in UTF-8 key
order, last decoded duplicate wins, arrays retain order, absent root
origins becomes [], and strings use exact compact escapes. Verified
`serde_json` 1.0.154 (zmij floating formatter). The C canonical encoder
emits into a fixed 2 MiB scratch buffer, parses at most 1 MiB with
a bounded yyjson pool (max16 MiB), rejects 128 open containers, sorts
decoded key bytes with original index tie-break, serializes only the
last occurrence, inserts missing root origins, and preserves arrays and
Unicode/compact control escapes. It inspects all raw numeric lexemes,
including overwritten duplicate values. Exact integer subset is
[-2^63,2^64-1] excluding -0. Fraction, exponent, overflow integer and -0
are explicitly UNSUPPORTED, never a digest/equality result. Rust -0
serializes as -0.0 and out-of-integer-range numbers can be rounded to
float; do not silently use yyjson/Ryu syntax as a substitute for pinned
serde_json parsing and zmij output. Floating cookie expiry is common. Keep
those exports on the original Rust import path until the C parser and
formatter reproduce the same canonical bytes.

C compares the full two canonical byte buffers (constant-time comparison
when lengths match), not hashes. The fingerprint function exists solely
for the synthetic differential test. Parser pool, sorted-entry arrays,
canonical buffers and test stdin allocations are explicitly cleared before
free; no credential/key/normalized bytes are printed by C; no actual
account data used. Rust oracle receives synthetic bytes only, its
canonical output is captured privately in the test process and hashed
there, not logged. No promise of process-wide zeroization or OS paging
control; verification of real credential handling requires separate
memory/lifetime review. Caller-owned input clearing remains the caller's
responsibility. Output and memory bounds are fail-closed. The differential
tests exercise the encoder alone, with no database, multipart input,
filesystem state, browser or external service.

`sau_canonical_policy_differential.py` compared 121 exact supported
synthetic digest/length vectors against the original canonical function;
13 unsupported numeric cases fail closed (including overwritten duplicates),
15 rejected, 6 exact canonical equality decisions. Large 1MiB/dense
arrays/many duplicates, nested ordering, UTF-8/escapes, integer extrema,
default origins and deterministic randomized trees were included.
Standalone C build and ASan/UBSan/leak tests verify this test-only target.
The opt-in standalone import wires this subset to a multipart handler and
account transaction. Full parity still requires exact number parsing and
formatting, including f64 boundaries, and isolated verification of the
complete HTTP-to-worker flow. The independent raw ingress issue remains
open for account deletion.
