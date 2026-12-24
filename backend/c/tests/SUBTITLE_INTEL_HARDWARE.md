# Intel hardware read-only migration (partial)

Original source reviewed: `rust/src/subtitle_remaining_v1.rs::intel_hardware` and env helper, original route and authentication via `rust/src/browser_gateway_v1.rs`, native service guard, `rust/tests/subtitle_remaining_v1_focused.py`; historical frontend references indicate SettingsASRPage/SettingsAutoPage, current frontend checks ASR runtime/settings instead. Original handler uses node existence and fixed `/sys/class/drm/<Path.file_name>/device`, reads UTF-8 vendor/device attributes, canonicalizes device and driver symlinks, Intel vendor case-insensitive trimmed comparison, nullable model/slot/driver/PCI ID, exact missing-device or no-config OpenVINO messages and GPU=false.

The native C diagnostic matches missing node and existing DRM node when no native inference runtime configured. It only stats the configured render node; never opens it or launches a hardware command. Work is on the existing bounded off-loop filesystem lane (two admitted jobs), uses fixed sysfs basename, regular attribute files only, Linux O_PATH/O_NOFOLLOW held inode check before exact regular file reopen via /proc/self/fd with O_NONBLOCK, 4096-byte metadata cap, cancellation checks; no DB access or state changes. Invalid UTF-8 attr becomes missing/default. Intentional safety differences: an attribute substituted with symlink/FIFO/oversized file is not read (unlike unbounded Rust read); invalid UTF-8 driver basename returns null instead of lossy replacement; configured or kernel path system calls are not forcibly interrupted if kernel stalls (off-loop capacity bounds). These differences are outside normal genuine Linux sysfs attributes.

**Configured runtime remains partial/inventory_only.** Original `local_inference.rs::invoke` -> `invoke_direct`: absolute configured executable/lock/runtime paths, full two-permit 10-second admission/exchange gate, fresh nonresident `--serve` subprocess with env_clear + allowed environment and runtime-specific LD_LIBRARY_PATH, framed request/response up to 12 MiB, kill_on_drop and Linux PR_SET_PDEATHSIG with race check, reaped after probe. Native child `rust/native-inference/src/main.rs` devices operation bypasses accelerator flock but initializes OpenVINO Core and queries available devices. The C route deliberately returns explicit 501 when an existing DRM node would require this probe. Not safe to introduce an isolated runtime child without shared C model-admission/ownership lifecycle. No fake success, no real native accelerator/device operation, no production calls. Existing raw-path ingress alias blocker applies.

Test is private mount namespace only (refuse host PID1 namespace), fake `/sys/class/drm` bind mount with temp attributes and fake render regular file, random PG18 and four actual Rust/C API/HMAC processes per configuration. The original configured branch uses only a fixed synthetic `--serve` executable, verifies exact kind:devices framed request and offline env, responds CPU/GPU.0 without hardware. C configured branch verifies 501 and zero executable marker. Exact missing/present/non-Intel/invalid/missing/empty attributes, auth, intentional symlink/FIFO/oversized refusals and C health. No actual GPU or real native binary used.

Run: `VIDEOROLL_RUST_TEST_BINARY=/path/to/videoroll-v2 unshare -m --propagation private python3 backend/c/tests/subtitle_intel_hardware_differential.py`.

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
The existing live route's 501 configured branch remains deliberate; shared
native process/gate/admission lifecycle still not migrated. No registry
promotion or claim of actual successful hardware query.

Source-extracted Rust original missing/complete DTO, vendor compare and
post-invoke Value/has_gpu branch against C with injected fictional metadata,
returned Value and outcome. Test covers successful GPU/CPU/other device,
nonarray/null/missing/heterogeneous devices, nested Value, exact case/prefix,
Unicode trim, nullable metadata, missing branch precedence and conservative
caps. Run with compatible `VIDEOROLL_SERDE_JSON_RLIB` and
`python3 -B backend/c/tests/subtitle_intel_projection_differential.py <binary>`.
