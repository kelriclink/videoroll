# ASS cache storage and reuse acceptance plan

For local C renderers sharing a uid, base directory and filesystem with `flock`,
`VIDEOROLL_V2_ASS_CACHE_GLOBAL_MIB` bounds the sum of active **reservations**,
not filesystem allocation by unrelated writers. Each job reserves its retained
PNG budget, one scratch batch and blank (5 bytes/pixel + 64 KiB per PNG), plus
an allowance for block rounding and manifests. Free-space admission is deliberately
conservative. Use a dedicated filesystem/quota where a physical hard cap is needed.
A failed admission falls back to live overlay. A later admission reaps unlocked
job directories in the private versioned namespace, never old arbitrary `/tmp` files.

Run from the repository root:

```sh
cc -std=c11 -Wall -Wextra -Werror backend/c/tests/render_cache_storage.c -o /tmp/vr-cache-test
timeout 10 /tmp/vr-cache-test
VIDEOROLL_C_TEST_BINARY=/4t/vr-r6-visibility-build/videoroll-c python3 backend/c/tests/task_list_page_isolated.py
```

## Follow-up: reuse across tasks and codecs (not enabled)

The rasterizer is independent of encoder and bitrate, but the current output is a
mutable timeline and PNG set with no immutable publication protocol or font identity.
Keeping the working directory or keying on ASS alone could serve incomplete frames
or silently burn wrong glyphs. The current admission and cleanup contract therefore
retains no completed entries.

1. Introduce a distinct versioned immutable namespace. Key on effective ASS bytes
   after band rewriting, canvas and band geometry, pixel format/alpha, exact rational
   frame rate and planned times/duration, renderer/FFmpeg/libass versions and a pinned
   font/fontconfig content fingerprint. Disable reuse when font identity cannot be
   guaranteed. Exclude video codec, bitrate and job id. Scope to the same trust domain.
2. Under a per-key writer lock, build privately, validate all relative names, sizes,
   digests and timeline, fsync and atomically publish. Readers take shared leases;
   rebuild on invalid entries. Account published and building entries together;
   evict oldest unleased entries first. Never delete a live reader on crash recovery.
3. Test two encodes (H.264 then AV1, plus bitrate-only retry) with identical texture
   digests and zero second raster calls. Force misses for font, style, timing and
   geometry changes. Kill the writer before publish, corrupt a PNG, race two readers
   against eviction and verify correctness under disk pressure. Report persistent
   hits separately from within-job state/texture reuse.
