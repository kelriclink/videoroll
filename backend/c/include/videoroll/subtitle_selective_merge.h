#ifndef VIDEOROLL_SUBTITLE_SELECTIVE_MERGE_H
#define VIDEOROLL_SUBTITLE_SELECTIVE_MERGE_H
#include "videoroll/error.h"
#include <stddef.h>
#include <stdint.h>
typedef struct {const char *text; size_t length;} vr_selective_replacement;
/* Dormant pure parse_snapshot + merge. Supplied indices are already typed
 * 1-based usize-compatible values; worker admission/digest is separate.
 * No FS, model, lease, task or metadata mutation. 200 owns translated
 * typed cue JSON array, 400 invalid, 409 alignment conflict, 503 bounded
 * unqualified shape/number/output, 500 allocation. No partial result. */
int vr_subtitle_selective_merge(const char *snapshot, size_t snapshot_length,
                                const uint64_t *indices, size_t index_count,
                                const vr_selective_replacement *replacements,
                                size_t replacement_count,
                                char **response, vr_error *error);
#endif
