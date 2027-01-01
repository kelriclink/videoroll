# C SAU native executor and trusted DELETE ingress

This is an opt-in deployment recipe, **not** an installed production env or a
claim of real-account/platform qualification. The C HTTP role implements
imports, account checks, login sessions/cancellation, account deletion and
native publication admission. A dedicated C native worker consumes the durable
LOGIN/CHECK/PUBLISH queues and runs the installed SAU CLI. Native SAU here means
Douyin, Xiaohongshu and Kuaishou, **not Bilibili**. The durable protocol keeps
the existing `rust-sau-check`, `rust-sau-login`, `rust-sau-publish` engine labels
for compatibility; those labels do not identify the language of an executor.

## Build and offline/mock verification

```sh
sh backend/c/tools/build-backend.sh /tmp/vr-c-build
ctest --test-dir /tmp/vr-c-build --output-on-failure
sudo python3 -B backend/c/tests/sau_native_migration_http.py --binary /tmp/vr-c-build/videoroll-c
sudo python3 -B backend/c/tests/sau_native_executor_e2e.py --binary /tmp/vr-c-build/videoroll-c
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

The separate executor E2E requires root, `unshare`, mount, `strace`, the
`videoroll:videoroll` identity, installed SAU, Xvfb and Chromium. It runs the
installed SAU entrypoint/parser with headed Chromium on private display `:99`.
Only platform setup/check/upload responses are synthetic, fulfilled locally;
the worker has no network egress and uses disposable PG18, synthetic accounts
and owned fake media. It checks login credential persistence, CHECK, publication
preflight/media hashing, one child execution, terminal receipts, credential
refresh/cleanup and repeated-tick non-replay. This is not a real publication
receipt. Optionally register it in CTest with
`-DVR_WITH_SAU_NATIVE_EXECUTOR_E2E=ON` (default OFF).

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

## Native worker production prerequisites

Run `videoroll-c sau-native-worker` (one-shot: `sau-native-tick`) as a separate
supervised actor with the same native opt-ins. With native LOGIN or PUBLISH
enabled, the legacy `sau-check-worker` / `sau-check-tick` names delegate to this
shared actor; do not start an additional checker. A CHECK-only deployment may
still use the older nonroot checker. HTTP admission alone does not execute work.

* A **minimal root launcher must first enter private network and mount
  namespaces**, both different from PID 1. It must not hide PID 1 behind a new
  PID namespace. The worker compares namespace device/inode identities while
  root because Linux commonly denies service-UID reads of `/proc/1/ns`.
  Before opening the DB, credentials or media it clears supplementary groups,
  drops to `videoroll:videoroll` with `setgid` / `setuid`, disables retained
  capabilities and sets `NO_NEW_PRIVS`. Namespace-proof or identity failure is
  fatal; neither an env flag nor a fixture marker grants execution authority.
  Do not replace this with an unprivileged invocation that cannot inspect
  PID 1. The existing admission service template is not this root launcher.
* Provision independent absolute `SAU_RUNTIME_DIR` and `SAU_COOKIES_DIR`
  directories, each owned by **videoroll:videoroll, mode 0700**, not symlinks or
  shared writable paths. For example, provision a dedicated runtime and its
  `cookies` child. The worker pins these directories, a trusted executable and
  an exclusive cookie-directory flock. Never run two owners against them.
  Do not install test `sitecustomize.py` or mock platform hooks in production.
* Set `SAU_EXECUTABLE=/opt/social-auto-upload-rust/.venv/bin/sau`; install its
  virtualenv, browser dependencies and executable so the dropped UID can read
  and execute them. The entrypoint must be a regular executable not writable
  by group/other. Child environment is explicitly bounded (runtime HOME,
  PATH/PYTHONPATH, cookies, `DISPLAY=:99`, locale), not an inherited login shell.
* Verify **SAU's effective `conf.BASE_DIR / cookies` equals `SAU_COOKIES_DIR`**.
  Some installed SAU versions derive cookies from their Python base directory
  rather than honoring the environment variable. Configure/qualify the actual
  installed runtime; a matching env variable alone is insufficient. The
  private runtime working directory must also resolve all SAU imports/assets.
* Start **Xvfb on `:99` inside the worker's mount/network namespaces**, with its
  Unix socket visible to the dropped UID. LOGIN and PUBLISH are headed. Use a
  private X socket and appropriate access control; the isolated E2E's `-ac`
  fixture is not a production authorization recipe. Install/qualify Chromium
  under the sanitized child environment and `NO_NEW_PRIVS`.
* Make PostgreSQL reachable by a filesystem Unix socket and configure
  `DATABASE_URL` accordingly. The worker also verifies `inet_server_addr() IS
  NULL`; TCP-only DB access is rejected. Set `VIDEOROLL_V2_SAU_STORAGE_ROOT`
  (or `VIDEOROLL_V2_STORAGE_ROOT`) to the absolute owned storage root and give
  the service UID traversal/read access to selected media. Asset kind, task
  ownership, live object/ref, size and SHA256 must match before child launch.
* The root launcher/operator must configure the private network's DNS/routes
  and restricted platform egress for **real** use; `unshare --net --mount`
  alone creates an offline namespace, suitable only for the synthetic E2E.
  Keep the private PG socket and X display mounts accessible. No launcher or
  network policy is installed by this patch.
* Provision real credentials through import or interactive browser login;
  **real credentials remain to be imported/qualified**. Do not copy test
  credentials. Native scopes do not cover Bilibili. Configure bounded login,
  check and publish timeouts (`SAU_ACCOUNT_LOGIN_TIMEOUT_SECONDS`,
  `SAU_ACCOUNT_CHECK_TIMEOUT_SECONDS`, `SAU_PUBLISH_TIMEOUT_SECONDS`; legacy
  `SOCIAL_LOGIN_TIMEOUT_SECONDS` / `SAU_UPLOAD_TIMEOUT_SECONDS` take priority).
* Supervise the complete dedicated worker cgroup (`KillMode=control-group` or
  equivalent), including SAU/browser descendants. On retained/unknown execution
  evidence stop the actor and reconcile exact leases, cookie files and receipts
  before restarting; never retry an unknown publish or erase its evidence.
  An exited CLI with code 0 records `submitted` with `receipt_verified=false`,
  not proof that a platform accepted or published the media.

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
