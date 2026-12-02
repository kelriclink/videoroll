# Unified child-owned ASR broker

VideoRoll retains the Rust subprocess integration. The Worker launches
`videoroll-v2 asr-broker --root <storage-root>` and holds its stdin open as
a lifetime pipe. The broker owns a private Unix socket in
`<storage-root>/.asr-broker-v1/ipc.sock` (directory 0700, socket 0600).
A process-owned lock prevents competing brokers from removing a live socket.
There is no additional systemd unit, public TCP port, or database connection.
Worker startup eagerly opens the broker without loading weights; later
requests reconnect/start it if needed. Parent EOF closes the broker; Linux
parent-death fencing terminates its inference children.

## IPC and scheduling

Each socket connection sends one 4-byte big-endian length and JSON envelope.
Inference: {"op":"infer","timeout_ms":600000,"request":{...existing model DTO...}}
Status: {"op":"status"}. Replies: {"ok":true,"result":...} or a bounded error.
One connection per request permits concurrent backends. Local ASR and VAD
use the broker; non-ASR embedding/device discovery remain on their original
direct path. No changes to external Whisper/cloud ASR, durable task ownership,
subtitle checkpoints or translation. Local OpenVINO and CUDA are selected
by the existing task/default engine field, not silently interchanged.
There is one independent lane per backend (OpenVINO includes CPU VAD),
up to 32 inference requests admitted including waiters, 64 socket handlers.
OpenVINO hardware admission happens inside the broker. CUDA keeps the
existing exclusive YouDub GPU fence; dynamic cross-backend assignment and
ASR/YouDub simultaneous active CUDA inference are not enabled. This avoids
mixing checkpoints produced by different models. The existing idle model
eviction policy remains in force. Closing a request connection cancels it;
its checked-out subprocess is dropped and other backend remains available.

## Web monitoring

GET /subtitle/asr/runtime returns a live snapshot through the existing
VideoRoll API authentication surface. It never starts a process or loads a
model. The ASR settings page polls this endpoint every 3 seconds separately
from the editable settings form. It shows broker PID/uptime, configured
backends, queued/running requests, success/failure/cancel counters, mean
backend execution time, last ASR model/device and idle resident process IDs.
Running includes backend-internal resource admission/model loading; resident
lists show idle children, not checked-out children. Counts include VAD and
are process-lifetime counters, not durable workflow statistics.

## Validation

scripts/native/test_asr_broker.py exercises the actual broker executable
with fake framed model subprocesses on an isolated temporary root: two
backends overlap, same-backend requests serialize, model processes are
reused, status does not instantiate a model, duplicate owner is rejected,
disconnect cancellation kills only its backend, and parent EOF closes all.
No production data/GPU is touched. Real backend whole-video acceptance is
separate from this IPC test.

## Automatic local device assignment

The selectable auto-local engine is distinct from auto (inherit default).
It uses existing Large-v3 directories for OpenVINO and CTranslate2, with
SUBTITLE_AUTO_OPENVINO_MODEL and SUBTITLE_AUTO_CUDA_MODEL overrides.
The Worker submits active job counts and candidate availability to the
broker under a short PostgreSQL advisory transaction. The broker prefers
an idle CUDA lane when its shared YouDub fence and 10 GiB free-memory
observation allow it, then an unused OpenVINO lane, then balances task
counts with a CUDA preference on ties. If CUDA is busy, use OpenVINO
when eligible. The actual CUDA request still takes the exclusive GPU fence;
this is not a reservation of future GPU time. No concurrent active CUDA
ASR/YouDub or cross-GPU window sharding. The Worker stores the selected
engine/model in the current job result under the lease, so retries preserve
backend identity. Existing pre-CUDA OpenVINO checkpoints prefer their
previous backend. User-selected explicit engines remain honored.
The settings page displays active job assignments and selection reason.

Measured VAD retention in previous real samples: 7.04/30 seconds and
43.136/120 seconds. The 120 s warm broker measurement (2.545 s) is
47.15x relative to input, 16.95x relative to VAD-retained duration.
Not an isolated matched comparison with OpenVINO.
