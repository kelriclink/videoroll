# B151 dormant Linux OpenVINO native inference child transport

Source dependency B121 346d6ef2; compatible future process owner for B125
resident/permit controller, not a wired adapter. Original Rust
`local_inference.rs::Session::spawn/exchange/invoke_direct` uses fixed native
--serve, environment cleared, derived OpenVINO/TBB library dirs, offline flags,
GPU lock/slots, stdin/out frame 256KiB request/12MiB result. This source implements
the actual owned transport, not model selection/session scheduling or inference.

Independent numeric VR_WITH_UNQUALIFIED_LOCAL_INFERENCE_CHILD=1 is absent from
every repository target. Normal sources are stubs before any syscall, callback
or input parse. No caller or qualified operator exists; no model, device, file,
process, network, runtime, test, build or production action performed.

Future operator must pin and independently verify runtime ELF/root/library,
GPU lock/cache and model/audio paths, exact revision/identity, cooperative
model-use whole-lifetime lock, both exchange permits as original, isolated
process/descendant ownership, and all typed input data. This source accepts
trusted internal proof only. Root-owned non-writable regular single-link ELF fd,
validated /dev/null fd and fixed canonical config, no pathname execution.
No env inheritance; fixed --serve, allowlisted derived OpenVINO/Silero library
and lock/cache environment; offline flags, locale. Runtime PATH/HOME/device env
variants, CUDA Python/metrics bridge and additional launch policy held.

Linux _Fork with catchable signals blocked, child resets dispositions and unblocks only immediately before exec, parent restore required. Parent-death kill, no-new-privs, blocking one-byte launch gate after inherited peer close, execveat exact
pinned executable fd, fixed socketpair stdin/out, null stderr, close_range
unrelated descriptors. Parent requires default SIGCHLD/no auto-reap before fork/pidfd/reap, sole-waiter proof, pidfd and revalidates pinned ELF plus authority before
gate release; failure closes gate and retains exact child for sole waiter. Parent mask restoration failure retains poisoned ownership even with no child or after exact reap; no false clean release.
No process group/broad/numeric signals, no fabricated readiness; reply only
from the fixed channel. Child owner must prove executable and runtime spawn no
uncontained children and no escaped socket/FD copies; this is not descendant
containment. Cancellation/deadline and nonblocking poll/read/write use exact
BE32 framed bytes. Known request kinds embedding/asr/vad, complete JSON object,
true allocated response length, bounded actual frame, reject observed unsolicited/trailing bytes or EOF before next use; result parser remains
B121/B125. Any partial/cancel/invalid frame poisons and closes channel; explicit
pidfd-only kill and bounded waitpid reap, uncertainty retains handle (no repeated close/signal attempt) and model
ownership. Caller sole synchronous waiter, no concurrent call/pointer reuse.
No idle pooling, no release permit until exact reap; no claim of hard blocking
FD/FS syscall timeout or complete startup readiness without actual qualification.
Source only; no route/status changes.
