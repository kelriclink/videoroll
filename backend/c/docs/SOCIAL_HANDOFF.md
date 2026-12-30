# SAU single-intent handoff (offline core only)

`src/app/social_handoff.c` ports the single-intent part of Rust
`social_publish.rs:414–563`. **There is no production binding, CLI, worker,
or new HTTP route.** The account proxy's private method/resource allowlist
does not include publish. Nothing in this change extends it. Neither setting
environment variables nor linking `vr_services` starts a consumer.

## Admission and transport boundary

`vr_social_handoff_tick` takes an existing pool, immutable `vr_config`, a
trusted synchronous `post_once` callback and its borrowed context. It refuses
to claim without the callback, `VIDEOROLL_C_SAU_HANDOFF=true` (new, exact,
default off), and `config.social_publish_allowed` (existing
`VIDEOROLL_V2_ENABLE_SAU_PUBLISH=true`). The supported configuration is
deliberately narrower than Rust: `VIDEOROLL_V2_SOCIAL_PUBLISHER_URL` must be
exactly `http://127.0.0.1:18087`; `INTERNAL_API_SECRET` must pass the existing
service check; absolute `VIDEOROLL_V2_STORAGE_ROOT` and
`VIDEOROLL_V2_SAU_STORAGE_ROOT` must resolve to the same non-root directory.

Only already-admitted, first-attempt, non-mixed `rust-v2` / `sau_publish`
operations qualify. The core uses the physical `operation_inbox` row behind
`vr2_social_publish_intents` for the operation key, generation and row version.
It checks Rust ownership, license, cancellation, active valid matching account
in the shared DB, boolean platform preference and global pause. It checks the
Rust fingerprint over canonical JSON, task-scoped keys, latest matching assets,
live objects, exact intent pins, regular no-symlink files and size/SHA-256 for
both video and optional cover. Unsupported shapes stay queued; JSON numbers
must be integral, depth is bounded to 64, and the **PostgreSQL text** sizes
for metadata/options are limited to 64/16 KiB. Only known legacy and native
task directories with canonical UUIDs are supported.

A tick locks at most eight candidate intents (`SKIP LOCKED`) and sends at most
one. A corrupt candidate need not block the next one. Eight bad candidates or
the shared 30-second cooperative hash budget can still stop progress; inspect
and repair the queue rather than resetting attempted jobs. Each SQL statement
in the work transactions has a 5-second server timeout. After hashing, the
tick takes the scheduler claim advisory lock non-blockingly, rechecks pause on
a fresh READ COMMITTED snapshot, locks settings/task/account, verifies file
identity again and commits `dispatching` with `synchronous_commit=on` before
the callback. Deployment still requires trusted, immutable shared media and
the original admission/review checks; a path sent to a sidecar is not an FD.

The only adapter here is the offline driver. A future qualified adapter must
bind the same frozen origin and secret, authenticate as in `social_accounts.rs`,
pin the actual loopback destination, forbid redirects, proxies and **all**
retries, and enforce a total timeout no greater than 30 seconds. It must send
the exact borrowed JSON bytes once to the fixed platform path with no query,
copy at most 256 KiB of raw response into the caller's buffer and return the
HTTP status and exact byte count. Return zero on incomplete or uncertain I/O.
Do not retain any buffer, log payloads or credentials, or classify a 4xx as
safe to retry. No database connection is held across the callback.

## Outcomes

- `HELD` / `IDLE`: no handoff. Never claim on failed prerequisites.
- `RECORDED`: a 2xx response supplied a canonical non-nil job UUID, matching
  platform, matching task/account if supplied and a recognized state. Queued,
  submitting and processing become accepted. Submitted/published without a
  nonblank external ID or URL become accepted. Only submitted, published or
  failed release this intent's refs, in the same statement as the receipt.
- `UNKNOWN`: malformed, ambiguous, non-2xx, conflicting or missing proof of
  sidecar acceptance, or an explicit unknown receipt. Retain refs and only a
  fixed diagnostic; keep a job link only for a valid, nonconflicting receipt.
- `STALE`: another writer changed the claimed row (`xmin`/state fence).
  `UNRESOLVED`: DB failure or uncertain commit. Do not send after a lost claim
  acknowledgement, write twice after a lost receipt acknowledgement, or replay
  a committed dispatch. Existing stale/late reconciliation remains responsible
  for recovery. No `publish_jobs` or outbox writes occur here.

## Offline regression

From `backend/c`, with a full backend build configured, a cached
`pgvector/pgvector:pg18` image, local Docker socket and network namespace support:

```sh
cmake --build "$BUILD" --target vr_social_handoff_fixture
TMPDIR=/opt/videoroll unshare -n python3 -B tests/social_handoff/isolated.py \
  --parent-netns "$(readlink /proc/self/ns/net)" --driver "$BUILD/vr_social_handoff_fixture"
```

Replace the example `TMPDIR` with a short, writable, Docker-visible directory
outside the checkout (letters, digits, spaces, `_`, `-` and `/` only). The test
applies Rust migrations to a disposable networkless PG18 instance, uses a
private marked Unix socket and synthetic files, and injects replies on stdin.
It exercises opt-ins, media and policy rejections, exact requests, concurrent
exclusion, all states, malformed receipts, job conflicts, transaction policy,
atomic rollback, lost ownership and a crash after claim. No browser, real
credentials, transport or platform acceptance is tested or claimed.
