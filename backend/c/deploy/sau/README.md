# C SAU native admission and trusted DELETE ingress

This is an opt-in deployment recipe, **not** an installed production env or a
claim that the C browser-login/publish executors are production-ready. The C
HTTP role implements imports, account checks, login sessions/cancellation,
account deletion and native publication admission. The durable protocol keeps
the existing `rust-sau-check`, `rust-sau-login`, `rust-sau-publish` engine labels
for compatibility; those labels do not identify the language of an executor.

## Build and offline/mock verification

```sh
sh backend/c/tools/build-backend.sh /tmp/vr-c-build
ctest --test-dir /tmp/vr-c-build --output-on-failure
sudo python3 -B backend/c/tests/sau_native_migration_http.py --binary /tmp/vr-c-build/videoroll-c
python3 -B backend/c/tests/role_preflight_offline.py
python3 -B backend/c/tests/sau_process_paths.py
```

The HTTP regression requires `strace` and the existing local `pgvector/pgvector:pg18`
image, never pulls an image, creates a uniquely named PostgreSQL container
with `--network=none` and a private Unix socket, loads the existing test schema,
and removes only that exact container. It uses synthetic empty storage_state,
an exact-argument fake SAU check CLI and separate numeric child UIDs. It tests
real C API -> real C SAU HTTP/DB paths, concurrent import deduplication, check
settlement/cleanup, login/cancel, publication admission/replay, and the trusted
Unix DELETE chain with hostile proofs/UIDs/body/query/path aliases rejected.
It does not execute a real browser login or post to a platform.

The standard backend build enables `VR_WITH_SAU_CHECK_PROXY` and
`VR_WITH_SAU_LOGIN_PROXY`. Set either build-script environment variable to
`OFF` only when intentionally building a reduced deployment.

## Required operator opt-ins (do not copy test credentials)

All services need their existing `DATABASE_URL`, `INTERNAL_API_SECRET` and safe
storage/runtime settings. The API additionally requires the existing
`VIDEOROLL_V2_INTERNAL_TOKEN`. Use service-specific env files; in particular do
not give the ingress worker database credentials or the API internal secret.

On the API:

```ini
VIDEOROLL_C_SAU_IMPORT_PROXY=true
VIDEOROLL_C_SAU_LOGIN_PROXY=true
VIDEOROLL_V2_SOCIAL_PUBLISHER_URL=http://127.0.0.1:18087
```

On the C `service social-publisher` admission role (invoke the binary directly;
the older `start.py` API/checker pair is a reduced external-checker-only profile
and does not forward these full native admission settings):

```ini
VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK=true
VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN=true
VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH=true
VIDEOROLL_C_SAU_NATIVE_IMPORT=true
VIDEOROLL_C_SAU_LOGIN_CANCEL=true
VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX=false
```

Native LOGIN also enables the safe local cancel transition automatically.
`VIDEOROLL_C_SAU_LOGIN_CANCEL=true` remains useful for an admission role whose
login is handled by another owner. Native LOGIN/PUBLISH require native CHECK.
For each operation, do not simultaneously set its
`VIDEOROLL_C_SAU_EXTERNAL_CHECKER/LOGIN/PUBLISHER` alias and native flag.
Mutation listeners must be loopback or exclusive filesystem sockets; allowing
container binds does not override that restriction.

**Execution boundary:** these native flags enable the existing durable inbox
admission, not a resident login/publish executor. A C check executor is provided
by `videoroll-c sau-check-worker` (or one-shot `sau-check-tick`); run it as a
dedicated nonroot account with the same native CHECK flag, trusted
`SAU_EXECUTABLE`, `SAU_RUNTIME_DIR`, and private mode0700 `cookies` directory
(`SAU_COOKIES_DIR` must identify that directory). It holds an exclusive lock.
The C login/publish scheduler/process sources still have closed fixture-only
authority. Keep one qualified compatible external owner for those inboxes,
or finish/prove those executors before enabling live LOGIN/PUBLISH admission.
Do not enable admission in an unattended deployment without its consumer;
pending work does not mean a login or publication occurred. Do not run two
different owners against the same runtime/cookie directory.

Actual account validity and successful platform publication require the user
to import their own SAU storage_state/cookies or complete a browser login.
Never put those credentials in test scripts, command lines or logs. Return
non-501 validation/conflict/missing-account responses until prerequisites are
present; never synthesize a successful platform receipt or retry unknown work.

## Trusted Unix DELETE chain

The existing strict ingress contract remains mandatory. Ordinary TCP requests,
including ones with forged proof headers, cannot delete accounts. A trusted
first HTTP hop must validate the **raw** method/target/framing, strip all
client-supplied `x-videoroll-original-*` fields, then provide exactly one
`x-videoroll-original-method: DELETE` and one
`x-videoroll-original-target: <exact canonical target>` to the API Unix socket.
Targets must use lowercase hyphenated UUIDs, no percent encodings, query or
fragment. DELETE must have no body/Transfer-Encoding/Expect/Upgrade and either
no Content-Length or exactly one `Content-Length: 0`. Preserve existing API
authentication, authorization and route permissions at both hops.

Use three distinct nonroot UIDs: ingress, API and SAU. On the API role:

```ini
VIDEOROLL_V2_HTTP_SOCKET=/run/videoroll-api/http.sock
VIDEOROLL_C_SAU_DELETE_PROXY_UID=<ingress worker numeric UID>
VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET=/run/videoroll-sau/http.sock
```

On the SAU role:

```ini
VIDEOROLL_V2_HTTP_SOCKET=/run/videoroll-sau/http.sock
VIDEOROLL_C_SAU_DELETE_PROXY_UID=<API numeric UID>
```

Remove the corresponding explicit `VIDEOROLL_V2_BIND` / `VIDEOROLL_V2_SAU_BIND`
when selecting a filesystem socket. Each socket requires its own empty
mode0750 parent owned by the service UID/GID (no symlink, unsafe ancestor or
inherited ACL). The service publishes mode0660. Give the ingress UID the API
socket group, and the API UID the SAU socket group, not directory write access.
Do not reuse a socket parent as a log/runtime directory. The process checks
Linux `SO_PEERCRED`; even root connecting as the wrong peer UID is refused.

The API regenerates proof for its constructed `/accounts/<uuid>` next-hop
DELETE and connects directly via `VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET`.
It does not copy client proofs, retry, follow redirects or fall back to TCP.
The upstream SAU process independently checks API peer UID and its HMAC token.
Other resources continue to use `VIDEOROLL_V2_SOCIAL_PUBLISHER_URL`; if SAU is
Unix-only, an operator-owned local ingress to that same socket must provide the
configured loopback origin for non-DELETE resources. Keep that ingress local
and subject to the same service authentication; do not expose SAU externally.

Deployment must provision this ingress/group/socket configuration explicitly.
The regression supplies the trusted first hop with an isolated Unix client
running under the configured UID; it does not modify live ingress/services.
