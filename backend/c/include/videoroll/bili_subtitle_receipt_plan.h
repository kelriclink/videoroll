#ifndef VIDEOROLL_BILI_SUBTITLE_RECEIPT_PLAN_H
#define VIDEOROLL_BILI_SUBTITLE_RECEIPT_PLAN_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Debug-only dormant synthetic diagnostics. No upload permission, actual
 * receipt/media/hash/FS/account/lease/DB/transport or live worker integration.
 * A 501 result is an unqualified fixture hold, not a Rust API result. */
typedef struct { const char *data; size_t length; } vr_bili_subtitle_receipt_text;
int vr_bili_subtitle_receipt_diagnose(vr_bili_subtitle_receipt_text submitted,
    size_t part, int64_t cid, vr_bili_subtitle_receipt_text lang,
    vr_bili_subtitle_receipt_text track_marker, vr_bili_subtitle_receipt_text legacy_marker,
    const char **decision, const char **detail);
/* Pure lexical suffix projection over an inert marker; output may contain NUL.
 * Success with NULL outcome means the original returns None. Caller frees output. */
int vr_bili_subtitle_timeline_marker(vr_bili_subtitle_receipt_text source,
    char **result, size_t *length, const char **detail);
/* Arithmetic diagnostics only; no retry scheduling or state mutation. */
int64_t vr_bili_subtitle_retry_seconds(int32_t attempts, bool *exhausted);
#endif
