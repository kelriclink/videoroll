# B161 local OpenVINO native process binding (source only)

Dependencies B121 346d6ef2, B125 9f9ea6b7, B151 52e7c4fb + signal
correction 13d5f32e, exact integrated base 0f8002ea. Original
local_inference.rs::invoke_direct/Session and B125 actual scheduling
remain authoritative. New binding invokes B151 actual owned process
start/BE32 exchange/reap, not a fake result/another pool. B121 typed
embedding request/vector parser and B125 ASR admission, resident identity,
queue, scheduler and result parser preserved. CUDA/script/VAD broker,
model downloads/devices-only probe remain separate.

Independent hard-false authority and static NULL private registration
before any callback/clock/FD/model/process work. No public constructor
or installed operator. B151 and B125 numeric gates absent. Future
operator must own exact runtime, immutable executable/library/model/audio
FDs/path and device selection, whole-lifetime resident device/model-use
lease, exclusive sole child/reaper/descendant ownership, both shared
embedding permits and B125 current physical guard. No operator provided
or real inference executed. Authority may not be caller/request booleans.

B121 one-shot embedding acquires both common permits even CPU, exact
pinned typed root/dir/name/device, lease-backed child proof. B121 checks
paths then creates frame; binding verifies complete frame against same
owner, launches B151 once, exact bounded reply, validates ownership
again. Explicit confirmed child reap before model/permit release. On
unknown retains opaque owner and process internally, single exclusive
quarantine slot blocks any later embedding even if caller stack ends,
not idle pooling. Known no-effect releases only exact held lease.
B125 independently owns ASR pool/queue, physical guard and permits;
OpenVINO-only verify/physical/spawn/alive/exchange/reap callbacks use
same B151 fixed child protocol with retained resident device/model lease
and exact copied identity. Current frame proof must bind each actual
job/audio and its physical guard to resident model identity. B151
nonconsuming pidfd and empty-channel check for resident checkout.
Failure reaps or retains controller's exact child/lease; no parallel
duplicate pool, no fabricated readiness. B125 create now refuses
nonempty owner slot rather than losing a retained controller.

Holds: actual owner registration, model artifact paths/FD/mount locking,
all Rust/Python/C common permit and resident arbitration, immutable
runtime/credentials/namespace/descendant/sole reaper enforcement, B151
cleanup blocking syscall and signal-mask recovery, B125 trusted physical
guard API, CUDA/unload, device/VAD routing, actual graceful idle behavior,
full typed wire and inference parity. No actual files/models/devices/
process/DB/network/build/tests, no route/status/push or production change.
