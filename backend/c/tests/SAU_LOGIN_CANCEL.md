# Standalone native SAU typed login cancellation

Source contract: `rust/src/sau_login_native_v1.rs` `session`, `dto`, `cancel`,
`claim`, and `canceled`; `sau_account_native_v1.rs` protected standalone
router/HMAC; orchestrator `social_accounts.rs` UUID path and sidecar proxy;
`src/web/src/pages/SettingsPublishPage.tsx` DELETE/canceling UI; native login
isolated tests including pending cancellation, processing cancellation and
completed replay. The C proxy and standalone read contracts already exist.

`vr_sau_native_session_cancel` is a real typed database transaction core:
select and lock only the requested UUID under the login engine; pending →
completed with canceled DTO and both timestamps (leaves other fields
untouched), processing → canceling result and updated_at only, terminal or
other statuses unchanged. Read the same public DTO projection as the
standalone GET under the same transaction; return only after commit, with
rollback on errors. Foreign-engine and absent UUID return exact 404.
The original SQLx DTO materializes the whole request and result JSONB, even
ignored private fields, so the transaction validates both complete post-update
values before projection/commit. Old result values overwritten by a pending
or processing cancel are deliberately not validated. PostgreSQL emits JSONB
numeric text in decimal; the allocation-free scanner reproduces the
127-container depth limit and holds known impossible f64 magnitudes (at least
1e309 or 2e308) as 500 with rollback. Other finite but not exactly qualified
i64/u64 numbers (real/exponent/large integer) and >4 MiB whole fields/DTO are
conservative 503 holds with no durable writes. Null result is valid, distinct
from an oversized value. Whole fields are bounded in SQL before fetching.
Additionally, SQLx decodes final created_at and optional completed_at into
Chrono UTC DateTime. Nonfinite PostgreSQL timestamps and years above Chrono's
maximum 262142 are known invalid and return safe C 500 with rollback;
the original SQLx/Chrono path may instead panic and disconnect. Wire equality
is not claimed in that case. Outside UTC
years 1..9999 the conversion is conservatively held at 503 rather than
assuming to_char reproduces extended-year RFC3339. An old invalid completion
timestamp overwritten by pending cancellation is not checked. The timestamp
guard is also post-update under the same row lock.
This guard is only applied to cancellation; it does not claim full numeric
or arbitrary JSONB equivalence for the prior read route. The core
accepts already-validated UUID input and has no login-enable gate (the Rust
cancel also allows inactive login configuration). It does not launch, stop,
signal or otherwise manipulate a login/browser process, credentials, worker
or platform. Existing C cancellation flag, query timeout and DTO response size
bound are conservative local boundaries, not claims of arbitrary slow/huge
request parity.

This function is intentionally NOT wired into any HTTP mutation route.
Standalone raw LWS mutation alias safety and typed auth/UUID/error transport
must be qualified before activation. No route count change. Orchestrator
proxy and production worker remain unchanged.

Actual tests: strict C17 compile with -Werror; independent changed C object
and test driver linked with read-only base archives; original Rust router-only
example source unchanged at the comparison baseline. Test target Debug
EXCLUDE_FROM_ALL. Same private loopback namespace, random Docker PG18 instance
with network none, strict dummy socket DSN, owner-only fixture root and marker,
no ambient PG environment, fixed synthetic HMAC, strace connection/exec checks
as the direct intake fixture. No native checker or browser runtime started.
Preserve the original one-active-login unique index; Rust and C paired states
are seeded sequentially. Fixed all seed-time defaults rather than masking
unrelated differences in full-row comparisons.

Actual differential exit0: seven full-row states including terminal null and
non-string result state; 4 absent/wrong-engine cases; Rust missing/bad HMAC
refusal; 6 concurrent cross-language pending cancels converge to one exact
terminal DTO/timestamp; 8 statement/deferred update failure tests prove no
row changes; bad URI, PG override and wrong-marker guards. Independent
review correction adds actual full-row Rust/C comparisons for ignored request
numeric overflow and deep nesting, invalid terminal result, rollback with
old result overwritten success, 127/128 depth boundary, exact integer extrema,
and conservative 503 finite numeric and oversized JSONB no-write holds.
Additional timestamp comparison: infinity/-infinity/year294000 request row
created_at or post-update completed_at → C500 rollback vs Rust500 or
panic/disconnect with exact unchanged row + healthy router; old invalid
completion overwritten by pending → success; years 1/9999 exact DTO;
Chrono-valid year10000/1BC held by C at 503 with no mutation.
Exact POST/DELETE
HTTP parity is not claimed because C typed fixture has no HTTP inlet.

Reproduce after building the already-defined Rust example and explicit C
test target in an isolated checkout:

    cd rust && cargo build --offline --release --example sau_intake_fixture --target-dir .deps/sau-intake-target
    cd ..
    cmake -S backend/c -B backend/c/.deps/cmake-debug -DCMAKE_BUILD_TYPE=Debug
    cmake --build backend/c/.deps/cmake-debug --target vr_sau_login_cancel_driver -j1
    unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=$PWD/rust/.deps/sau-intake-target/release/examples/sau_intake_fixture VIDEOROLL_SAU_LOGIN_CANCEL_FIXTURE=$PWD/backend/c/.deps/cmake-debug/vr_sau_login_cancel_driver python3 -u backend/c/tests/sau_login_cancel_differential.py --fixture-netns'

Source-only scope: standalone cancel typed core, not start, claim, worker,
account checks, real browser handling or production routing.
