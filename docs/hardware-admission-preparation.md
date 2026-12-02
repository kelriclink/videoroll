# Hardware admission and ASR service preparation

## Shared local device budget

P1, P2 and other callers of native FFmpeg transcode now use the same
host-local hardware encode lane, keyed by the DRM character-device number.
A separate lane is reserved for local OpenVINO ASR on each explicitly mapped
device. The default is one hardware encoder and one ASR request per device.
This is conservative admission, not a dynamic bandwidth or VRAM quota.
The current local inference subprocess pool is otherwise unchanged.

- INTEL_GPU_RENDER_DEVICE selects the VAAPI render node.
- VIDEOROLL_V2_ASR_RENDER_DEVICE maps the default OpenVINO GPU to a DRM node.
  If unset, the render device is used for GPU/GPU.0.
- VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_0, _GPU_1, etc. explicitly map each
  OpenVINO index; a non-default index requires its own mapping.
- Both lanes use the shared storage root's .hardware-admission-v1 directory.
  Keep this path host-local and consistent for local service processes.
- Any future independent ASR service must acquire the same device lane, or
  use an explicit remote-device admission protocol. Existing global model
  exchange serialization, external Whisper, CPU inference and embeddings
  are not redesigned here.

Switch releases only after current hardware jobs have settled or been safely
interrupted. Old processes do not honor the new locks. A single long render
can delay another render; the reserved ASR lane is never held by the encoder.

## Metadata and telemetry

Actual FFprobe format duration is persisted in milliseconds for new and reused
video_raw assets during the download stage. Both native P1 and local P2
encoding now expose FFmpeg FPS, media seconds, speed and ETA via the existing
lease-fenced progress channel. Hardware admission wait is reported separately
from transcode execution. Remote render progress remains unchanged.

## Mixed audio

The existing streaming FFmpeg filter and AAC output quality remain unchanged.
The new cache verifies both input hashes, FFmpeg identity, output size and
hash. Success is written atomically and reset invalidates the receipt.
The initial encoding cannot resume mid-AAC stream; a complete verified mix
can be reused. FFmpeg progress updates the merge_video stage.

Real 60-second excerpts from a long-video task, two different start offsets:
auto / 1 / 2 / 4 filter threads averaged 3.881 / 3.781 / 3.744 / 3.735 s.
Decoded PCM hashes were identical within each excerpt. This small difference
does not justify changing production audio settings.

## Demucs measured on V100, December 2, 2026

15-second mixture made from previously separated stems, two trials in reverse
order, same sample and seed per trial. Idle VoxCPM resident verified and both
production locks acquired exclusively. SHIFTS 1/2/3 median wall times:
2.246 / 3.763 / 5.364 s; vocal proxy SI-SDR:
34.117 / 34.509 / 34.790 dB; accompaniment:
2.112 / 3.628 / 4.801 dB. These stems are proxy references, not independent
ground truth. Retain production SHIFTS=3 pending larger listening tests.

## Bilibili native subtitles

P2 append and subtitle-draft claims share the existing transaction admission
fence and cannot run concurrently on the same publication. Revisit confirmed
P2 subtitle extension even without new append work. Log archive_view,
upload_srt and draft_preSave failures separately. Never replay uncertain
preSave receipts; code 79008 remains unresolved without verified platform
evidence.
