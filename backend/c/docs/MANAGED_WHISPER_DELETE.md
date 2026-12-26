# Actual private managed Whisper model delete (source only)

Rust subtitle_models_v1::remove_model validates the trimmed model name,
checks the V1 settings write gate, canonicalizes the configured Whisper
directory and removes an existing real model directory, returning 404
if missing, 400 for invalid name or non-directory/symlink, and deleted
true only after removal. This private C adapter uses the existing
journaled quarantine/verified recursive removal owner rather than a
path-driven remove_dir_all. The ordinary legacy caller-asserted proof
entry remains hard-off even in the managed build; embedding delete is
not granted dynamic settings generation authority by this source.

Only the independently authenticated model-domain capability (root
supervisor, immutable dedicated Whisper root, exact current environment
root, actual write gate, mount/UID/process/namespace/lock identity)
can enter the private shared EX acquisition. The exact selected name is
typed before acquisition. Startup and actual held-EX admission recheck
all reserved orphan prefixes; no missing/no-op response can bypass the
held-EX orphan check. Every destructive or recovery boundary and bounded
walk rechecks the current domain/root and actual EX owner, plus deadline
and cancellation. Any acquired uncertainty poisons the domain and retains
the exact owner; temporary close errors record exact historical fd/errno,
never retry by numeric descriptor. No external or arbitrary root
selection, no new model creation or shared Rust-root claim.

The journaled existing core records durable original-model intent and
fingerprint before quarantine creation; confirms quarantine/move phases,
and verifies the same model digest before irreversible erase. It fsyncs
the namespace and records terminal removed or qualified restored phase.
The real common EX owner release verifies terminal namespace and removes
only its exact active journal. Success is returned only after that release
and a final current-domain/liveness acknowledgement. If receipt delivery
loses authority after a known terminal effect, hold without retry or fake
rollback. Orphan recovery is a hold for the trusted supervisor, never an
automatic sweep/adoption. Existing default builds keep all operator flags
off. Actual H1 startup, authentication and raw route registration are
separate owners; no real filesystem operation or test was run.

## Resumed from the 3ed86a8a main checkout

The earlier isolated 4074b288/a4a254a7/4b459ee5/06a6e597 owner/domain/journal
source is carried forward on the unchanged model owner and delete base. The
new `private_whisper_delete_h1.c` extracts only the prior 8c4085ad literal
Whisper DELETE receiver and one-use peer monitor, rather than pulling in a
combined Bilibili/SAU/recommendation stack. The frontend uses the route
`DELETE /api/v1/subtitle/models/{name}` (SettingsASRPage), Rust outer auth
selects `x-videoroll-v2-internal-token` before `authorization` (including
empty presence), and browser `decode_path`/allowlist routes to the concrete
subtitle service. This private subset admits only literal ASCII names and a
single qualified bodyless H1 request with a real completion callback. Dot
segments and wrong paths are browser refusals; literal `download`/`upload`
return 405 with `Allow: POST`, not model deletion. A configured token is
compared in constant time. Encoded aliases, queries, cookie auth, ambiguous
framing, nonzero bodies and pipelining are held/refused rather than claiming
full Rust parity. There is no DB setting write or arbitrary request root.

`VR_WITH_PRIVATE_WHISPER_DELETE_H1` defaults OFF and requires an exact
reviewed `VR_WHISPER_DELETE_LLHTTP_VERSION` for the `libllhttp` package. It
builds only explicit EXCLUDE_FROM_ALL, noninstalled targets; the owner
macros are target-local and do not alter the original hard-held LWS delete
preflight or ordinary `vr_services`. The private target has no combined
recommendation/SAU business source, and no new production CLI or deployment.
The driver requires a literal disposable `/tmp/vr-whisper-delete-fixture-`
root with six alphanumeric characters followed by `/models`, inherited
listener and unnamed supervisor socket, dedicated nonroot credentials, and
the same real supervisor/domain proof. It cannot issue its own proof. On a
retained uncertain domain/operation the driver remains alive for supervisor
recovery instead of silently releasing its held descriptors. The fixture is
not a standalone production deployment tool.

`private_whisper_delete_frame.c` exercises the actual bodyless receiver and
shared admission over a private socketpair (canonical names, auth precedence,
static paths, dot aliases, invalid UTF/URI subset, duplicate/framing/pipeline
holds); it never receives a model domain or performs filesystem mutation.
The owner driver is only integration source; a separate trusted root
supervisor, independently provisioned isolated mount, UID/GID, lock and
actual namespace descriptor offer must still be constructed/qualified for
positive DELETE/Rust comparison. Existing live runtime and shared directories
are explicitly outside scope. No build/configure/test, no actual file
operation, no production enablement. DELETE inventory stays partial; success
means only known journal terminal release plus current authority, not that
any real deployed endpoint has been verified.
