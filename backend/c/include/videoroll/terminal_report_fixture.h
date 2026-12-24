#ifndef VIDEOROLL_TERMINAL_REPORT_FIXTURE_H
#define VIDEOROLL_TERMINAL_REPORT_FIXTURE_H
#include <stddef.h>
#include <stdint.h>

/* Dormant hypothetical numeric report only. Supplied rows are invented
 * post-observation counters, never actual tasks, files, deletion receipts,
 * eligibility, owner/state, filesystem/SQL/host or cleanup instructions. */
typedef struct {
    int64_t assets_len,subtitles_len,deleted_assets,native_assets,deleted_subs,native_subtitles;
    int64_t task_deleted,native_count,task_pending;
    uint64_t task_bytes;
} vr_terminal_report_shared_row;
typedef struct {uint64_t removed,released;} vr_terminal_report_native_row;
/* Nonnegative signed counters and checked addition, at most 32 rows per
 * list. Unsigned bytes/dirs saturate exactly. Returns hypothetical original
 * display DTO only; no actual operation. Caller frees JSON. */
int vr_terminal_report_project(const vr_terminal_report_shared_row *shared,size_t shared_count,
    const vr_terminal_report_native_row *native,size_t native_count,char **json,const char **detail);
#endif
