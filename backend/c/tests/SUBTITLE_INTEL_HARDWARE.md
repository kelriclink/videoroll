# Intel hardware read-only migration (historical partial + B75 implemented)

Original source reviewed: `rust/src/subtitle_remaining_v1.rs::intel_hardware` and env helper, original route and authentication via `rust/src/browser_gateway_v1.rs`, native service guard, `rust/tests/subtitle_remaining_v1_focused.py`; historical frontend references indicate SettingsASRPage/SettingsAutoPage, current frontend checks ASR runtime/settings instead. Original handler uses node existence and fixed `/sys/class/drm/<Path.file_name>/device`, reads UTF-8 vendor/device attributes, canonicalizes device and driver symlinks, Intel vendor case-insensitive trimmed comparison, nullable model/slot/driver/PCI ID, exact missing-device or no-config OpenVINO messages and GPU=false.

The native C diagnostic matches missing node and existing DRM node when no native inference runtime configured. It only stats the configured render node; never opens it or launches a hardware command. Work is on the existing bounded off-loop filesystem lane (two admitted jobs), uses fixed sysfs basename, regular attribute files only, Linux O_PATH/O_NOFOLLOW held inode check before exact regular file reopen via /proc/self/fd with O_NONBLOCK, 4096-byte metadata cap, cancellation checks; no DB access or state changes. Invalid UTF-8 attr becomes missing/default. Intentional safety differences: an attribute substituted with symlink/FIFO/oversized file is not read (unlike unbounded Rust read); invalid UTF-8 driver basename returns null instead of lossy replacement; configured or kernel path system calls are not forcibly interrupted if kernel stalls (off-loop capacity bounds). These differences are outside normal genuine Linux sysfs attributes.

**Historical baseline: configured runtime remained partial/inventory_only.** Original `local_inference.rs::invoke` -> `invoke_direct`: absolute configured executable/lock/runtime paths, full two-permit 10-second admission/exchange gate, fresh nonresident `--serve` subprocess with env_clear + allowed environment and runtime-specific LD_LIBRARY_PATH, framed request/response up to 12 MiB, kill_on_drop and Linux PR_SET_PDEATHSIG with race check, reaped after probe. Native child `rust/native-inference/src/main.rs` devices operation bypasses accelerator flock but initializes OpenVINO Core and queries available devices. The C route deliberately returns explicit 501 when an existing DRM node would require this probe. Not safe to introduce an isolated runtime child without shared C model-admission/ownership lifecycle. No fake success, no real native accelerator/device operation, no production calls. Existing raw-path ingress alias blocker applies.

Test is private mount namespace only (refuse host PID1 namespace), fake `/sys/class/drm` bind mount with temp attributes and fake render regular file, random PG18 and four actual Rust/C API/HMAC processes per configuration. The original configured branch uses only a fixed synthetic `--serve` executable, verifies exact kind:devices framed request and offline env, responds CPU/GPU.0 without hardware. C configured branch verifies 501 and zero executable marker. Exact missing/present/non-Intel/invalid/missing/empty attributes, auth, intentional symlink/FIFO/oversized refusals and C health. No actual GPU or real native binary used.

Historical run (superseded by the B75 isolated mount+net+Unix-PG harness).

## Dormant configured result projection (synthetic only)

The original `intel_hardware` missing node/sys early return precedes all
metadata and inference. Existing node/sys: trimmed case-insensitive Intel
vendor comparison independently sets available, optional PCI ID trimmed,
slot and driver are already obtained canonical components. The configured
`local_inference::invoke({kind:devices},10s)` success returns arbitrary
`Value`; the original DTO clones its `devices` field (missing/null -> null,
nonarray retained), sets error null and GPU availability iff an array
contains a string beginning case-sensitively `GPU`. Invoke error and
unconfigured are distinct fixed messages with empty arrays; missing node
retains the separate original message and ignores later specimens.
`Session::exchange` and native devices operation were reviewed, but this
component receives only an already-returned normalized synthetic Value;
not an IPC envelope, provider, host or model. No current frontend direct
typed field use found; original wire DTO remains 11 keys.

`vr_subtitle_intel_project` is linked only into a standalone test. It
projects the complete original DTO from synthetic metadata/outcome, preserving
null vs empty strings and arbitrary returned `devices` Value within bounds.
Metadata is UTF-8, NUL-terminated, <=4096 bytes (already-returned render
string nonempty; not raw environment/path); Value precondition normalized
JSON (unique object keys), bounded 8192 nodes, 64KiB string bytes, depth127,
finite numbers; output <=1MiB. Conservative hold only if reached input
violates bounds; unavailable node and failed/unconfigured outcome do not
inspect irrelevant returned Value. No filesystem operations, process,
network, actual GPU/model/telemetry, credentials, DB or live route change.
At that baseline, the live route's 501 configured branch remained deliberate; shared
native process/gate/admission lifecycle still not migrated. No registry
promotion or claim of actual successful hardware query.

Source-extracted Rust original missing/complete DTO, vendor compare and
post-invoke Value/has_gpu branch against C with injected fictional metadata,
returned Value and outcome. Test covers successful GPU/CPU/other device,
nonarray/null/missing/heterogeneous devices, nested Value, exact case/prefix,
Unicode trim, nullable metadata, missing branch precedence and conservative
caps. Run with compatible `VIDEOROLL_SERDE_JSON_RLIB` and
`python3 -B backend/c/tests/subtitle_intel_projection_differential.py <binary>`.

## B75: configured native device-only exchange

Source-first: original complete `subtitle_remaining_v1.rs::intel_hardware`,
`local_inference.rs::invoke/invoke_direct/Session::spawn/Session::exchange`,
OpenVINO permit selection and probe eviction, native-inference
`devices` operation and accelerator-lock bypass, existing browser and
standalone HMAC routes, frontend/runtime DTO. The original configured device
probe is a fresh nonresident subprocess, not a general model session. It
consumes both process-local OpenVINO permits, has 10s for gate/admission and
exchange, sends only BE32-length-prefixed `{"kind":"devices"}` with
`--serve`, requires success boolean true and present (possibly null)
result, then copies arbitrary `devices` Value (missing is null). GPU is only
a case-sensitive `GPU` prefix in an array of strings. Failure maps to the
fixed 200 DTO with empty devices and "OpenVINO runtime device query failed".
The missing-node early return still bypasses configured runtime entirely.

Production C uses a separate device-only admission owner shared by all
calls within the same process; no C general model exchange exists yet,
and future direct model exchange must coordinate with it. No claim of
sharing with Rust/other workers or resident ASR/embedding pools. The C
adapter only accepts operator-set absolute executable/runtime/lock paths.
Canonical executable and runtime-library directories must exist under
root-owned non-writable directories, executable is a root-owned ordinary
non-setid executable. No request-controlled path/argv/environment, no shell.
The fixed native environment allow-list and runtime library variables
mirror Rust; all other environment (including DB and API credentials) is
excluded, offline flags enabled. PATH/HOME and selectors, optional cache/metrics bridge and library/runtime roots are operator configuration, not untrusted per-request input; operator must keep those paths and runtime packages trusted. Trust policy is stricter than original
Rust for non-root-owned runtime distributions. Root package changes and
kernel pathname stalls are outside the hard deadline guarantee.

The bounded worker uses one monotonic 10s gate/IPC deadline, BE32 fixed
request, maximum 12MiB response, lexical 127-container bound before JSON
parse, exact bool/result last decoded key semantics and recursive
last-key Value copy via existing normalizer. The child is owned by the
calling thread, fixed `_Fork` + async-safe Linux descriptor setup,
PR_SET_PDEATHSIG/SIGKILL with parent race check, process group, close all
other FDs before exec. Nonblocking socket send MSG_NOSIGNAL and stdout
read/poll are cancellation-aware, release gate only after owned kill/reap;
the response doesn't require EOF. Parent-death signal covers the leader,
not arbitrary descendants that escape the group; trusted native probe
does not start an external process tree. Out-of-memory/host kernel stalls
are not claimed identical under pathological input. Existing sysfs
metadata safety holds and raw-path ingress alias blocker remain.

The replacement actual differential harness requires pinned Rust/C binary
SHA256, private mount and network namespace distinct from parent and PID1,
no shared mount propagation, lo-only/no routes, synthetic DRM bind and
root-owned temporary native specimen + library directories. Link's /4t
root is writable, so use a root-owned separate worktree-sibling temporary
directory under /opt/.webcodex-worktrees, not the real runtime or main
checkout. Cleanup uses independent stop/trace attempts, exact PG name/label/id/bind/network/image ownership and absence proof, and exact private mount pre/post inode and mountinfo restoration proof (metadata only for original DRM). Stop/group and all traced process/thread absence are independent of wire/argv assertions; if process absence is unproven, never restore the real DRM mount, retain private synthetic namespace/root and hold the test slot for reconciliation. PG mount must be RW and exact owned identity. Before removing a successful fixture, recheck its original root inode and entire trusted path. The owned root is retained on any test failure or cleanup uncertainty, never auto-deleted. Use disposable Unix-only PG, exact successful argv/connect and C parent-death/group-kill/reap trace and all-table row digests. The
mock supports exact framed success/arbitrary/null/missing, errors,
malformed/deep/truncated/invalid length and full timeout; test both
canonical browser and HMAC normal routes, unauthenticated refusal,
unconfigured and missing node, metadata safety holds, C-only trust refusal,
serialized pressure/health and disconnect recovery. No real native
executable, hardware, model, provider or production database is used.

Independent review and actual terminal0 qualify exactly the subtitle_service
GET /subtitle/hardware/intel for partial → implemented, with contract_status
remaining inventory_only. No production deployment, live hardware or model
probe, raw ingress equivalence, future Worker gate sharing or full contract
certification is claimed.

## Exact reviewed evidence

- Private base `82b799481a29b350dc1a62fa49c0b1fbe1838c3e`.
- Original Rust reference built from `8c265a10d8cf5ad646abe5a055201677ab93a3a2`,
  SHA256 `9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`.
  Full rust/ delta between reference and base is only unrelated Bilibili
  batch reconcile additions; exact relevant original 15 source/auth/router/
  catalog/Cargo blob fences are checked before/after actual validation.
- Rust subtitle_remaining_v1.rs SHA256 `46b375a39d32161dafbe41dee3af4a720f1f85d0ed14e335e0896ade50084c95`;
  local_inference.rs `9ed08ec4d4744ce5ba83998c1d7188cc1b5e9500e61ce9843785256dfac0c586`;
  native-inference/src/main.rs `de873bc8fb4d0d01b881afff8217e962e2cbb89dce23d0d10e8d5feaaadcbf33`.
- Tested native device C source SHA256 `a55abfd15d01e600694ec7b7519d841ce6c0877478f8ac1caaeb4ab4eb41881e`;
  reviewed harness SHA256 `eee5828cd5dea7ae0fa42b1adad749e245df951d05aee93e6439daf82f9eeac4`.
- Exact tested pre-inventory diff SHA256 `5bc5b8a425fc440f7b1741582ac8be6d52fb4d43bf8da2363a3622040fa32115`;
  stable patch `8e9f73e8020ff32e5ee9ea3f9cf9f9ff0a0fb9e8`.
- Actual normal C Debug backend-libraries build (offline -j1)
  `wc_job_8UHRSLbqa28VxgyI`, exit 0, binary SHA256
  `d77f75eae470e81fbaa8f58372efbd626afddbd8f8257297a22e7d0a3520ee0b`.
- Actual isolated Rust/C browser + HMAC `wc_job_1mMGZgr_yvVsCFtR`, exit 0.
  17 configured frame cases per listener (68 across four actual listeners):
  arbitrary/duplicate/null/missing device Value, malformed/truncated/deep/
  zero/oversize/false result and real synthetic 10s timeout, then recovery;
  exact missing/unconfigured metadata, unauthorized refusal, C-only trust
  and synthetic unsafe-attribute refusals, serialized pressure and health,
  disconnect recovery, all-table private PG fingerprint unchanged, exact
  argv/connect and parent-death/group-kill/reap trace. Process/group absence,
  private DRM inode/mount restoration, exact PG cleanup and root identity
  removal passed. Separate read-only check proved exact PG and temp root
  absence, plus unchanged source and both binaries. No real GPU, model,
  native executable, provider, user data or production route exercised.