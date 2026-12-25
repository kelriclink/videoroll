# B72: actual resource HTTP sampler

Source of truth: Rust system_resources.rs sample_uncached (eight-key object),
sample (effective subtitle.auto_profile before 3s key cache), nvidia_sample
(10s completion cache including null), and frontend renderManagement.ts
10s request budget. Do not confuse host metrics with render worker metrics.
realtime.rs uses the same Rust sampler; C WebSocket is a separate unstarted
route. The new C resource sampler is owned per orchestrator HTTP context and
can be shared when realtime is migrated. No production deployment.

This change wires normal authenticated GET /system/resources through the
existing off-event-loop request job; there is one owned sample worker and
an independent cache for NVIDIA. Every admission rereads effective DB
profile. CPU, cgroup v2 and qualified v1, disk and GPU probes now have fixed
production adapters instead of invented unsupported values. The original
bounded projection code and cache are reused. Native probes admit only
root-owned non-writable fixed /usr/bin executables, explicit no-shell
argument vectors and empty environment except LC_ALL=C. Refuse arbitrary
PATH, symlink binaries or untrusted components. Trusted proc fd and actual
cgroup v1 mount-ID/controller proof, nofollow same-mount child reads, actual
affinity and quota, bounded source fields and CPU sampling. Intel metadata
only from valid DRM character device path and canonical /sys/devices
directory with verified sysfs, nofollow child fields, streaming fixed
intel_gpu_top second sample; NVIDIA fixed query and bounded private numeric
PID cmdline read, role only, private bytes cleared; readiness root-owned
non-writable regular file; concurrent disk commands; off-loop worker
cancellation and cache drain. Timestamp RFC3339 includes subsecond value
and valid offset. Telemetry is null when genuine probe is unavailable;
do not turn inability to acquire trusted proc root into fabricated zero.

Conservative bounds remain: profile and output caps, fixed binary path/trust,
same-mount kernel roots and no unsafe fallbacks, finite proc/files read and
command deadlines. Original Rust invokes via PATH and accepts more
filesystem configurations; no claim of full parity across unsupported
mount layouts or tool path policy. Kernel syscalls/process teardown or
synchronous DB I/O are not guaranteed hard wall deadlines. No lifecycle
deployment, WebSocket implementation, actual host hardware qualification or
complete API contract certification is claimed. Independent review and the
successful isolated wire test justify inventory promotion of exactly the
orchestrator GET /system/resources from not_started to implemented. Keep
contract_status inventory_only; no contract_verified promotion.

The EXCLUDE_FROM_ALL fixture binary replaces only the resource runtime
translation unit at link time, with compile-time private fixture provider
branches; normal HTTP/auth/DB/cache/projector are shared. Installed binary
has no fixture path/env override. A separate isolated Python wire fixture
requires explicit binary and oracle SHA256, private mount/net namespace
distinct from parent and PID1, lo-only/no routes, disposable exact Unix PG,
synthetic roots/commands, capped response, fixed private runner affinity,
auth, profile reread/both cache expiries, readiness fresh/malformed/absent,
bounded fake disk timeout, pressure and health/disconnect recovery,
all-table snapshot and exact successful argv/connect trace. The reference
uses the previously source-extracted
actual Rust sample_uncached oracle and synthetic mounts in a nested private
mount namespace; it is not a production Rust listener, and timestamp fields
and synthetic media path are compared semantically. The installed normal
C binary was built but never executed for resource metrics in these tests.
No actual host telemetry, GPU command or public network was exercised.
Do not execute the normal production binary's resource handler in fixtures.

## Reviewed evidence

Base `b5c1d5e4eeac4871f25acf5d83adb7113e8f98cc`. Normal and fixture C17
Debug backend builds passed (`wc_job_PEYXiXjdcOwLPH5u`, exit 0, `-j1`,
backend libraries ON). Reviewed production runtime diff SHA-256
`c4367e3418e10a9e4fdea4eafdfaa3117fbb22f3c5bf681eff15be1e4742692f`.
No production service switch.

- Normal C binary SHA-256: `f90cbf7c772c25ca4493d51d5a122aab9135540edb943f6ff633b51a95e4b149`.
- Fixture C binary SHA-256: `462e24c03713fe0e26742c51e034e6f9c5b3c9f7234c5dad0221aa678cbbcc26`.
- Extracted Rust oracle source SHA-256: `bd172db2a7b587244af3230310c63efaa68a14fd4d631f6e3df8e6b8b859c20e`.
- Offline oracle binary SHA-256: `e12988234d509be056ef19ee3c8c9edf61a427e94bcc4779695521beeca96f48`; rustc job `wc_job__BNhmdTm56Bv6FHN` exit 0.
- Rust system_resources.rs: `662c0b4ec62219a64ea3578a3272fa79f1a169b3efddafbd9541cfa524aa758a`.
- Rust realtime.rs: `77f0247e1b0d0795230be11b99f14b87cbf88dcd5b586bc47aa167e29ccb14b3`.
- Cargo.lock: `2e07fe45e794b91de7564c7cc1c8a68ee60cd5255ba6213613b4e2b401c35836`.
- Prior extraction fixture: `6681b2ee84e0d538f29f65a10d02198b64ba931b7b75e8812431ec12785df516`.
- Prebuilt pinned serde_json rlib: `574839abb42348fff356ab5782ba0badc120db2121e5f3725c75004847fbc20e`; full Tokio rlib: `d6f29a3b357b50cb205d9ab5b96d3656dd6a2a6afef0ff35e44d11c787e9c8fc`.
- Reviewed wire fixture SHA-256: `740cd8dd0fb5d379cb6e7d86adc1b33d5ab58e3640d1829540d1bfb1dff398d6`.
- Tested full pre-inventory diff SHA-256: `846a78507f1a9f32e1ffa2a71983613beca32633102ae10511bd8b8f26b008a0` (stable patch `7362d3280fd11ac62bfc793e1c933f1c439fd53a`).

First wire attempt `wc_job_0VFJ3S6ABG95JDdJ` exit 1 at combined profile-change
NVIDIA-cache/DB equality assertion. The reviewed fixture-only correction
batched all-table full-row fingerprints into one aggregate query (after a
read-only table listing), separated both assertions and anchored the cache
age monotonically. All production C source and binaries remained unchanged.
Actual rerun `wc_job_ilnfQ23RCzZWJOAn`, exit 0: 8 full synthetic resource
snapshots match the Rust oracle, unauthorized request rejected, exact cached
body, profile-key refresh under independently measured NVIDIA age ~1.31–1.42s,
both expiry intervals, fresh/malformed/absent readiness, timeout, admission
pressure plus health, disconnected client recovery, unchanged private PG
full-row fingerprints, exact successful argv and Unix-only PG connect trace.
Separate read-only check proved disposable PG and temporary fixture directory
absence; pre/post binary and diff hash fences passed.