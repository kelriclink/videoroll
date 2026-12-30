#ifndef VIDEOROLL_SUBTITLE_EXTERNAL_H
#define VIDEOROLL_SUBTITLE_EXTERNAL_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include <signal.h>

/* Only the single-slot subtitle worker owns local inference sessions. */
void vr_asr_runtime_start(const char *root);
void vr_asr_runtime_watch(const volatile sig_atomic_t *stopping);
bool vr_asr_runtime_poll(void);
void vr_asr_runtime_close(void);

/* Recover a registered subtitle snapshot or execute one explicitly eligible
 * subtitle stage with caption selection or ASR. Both operations share the existing queue lease. */
bool vr_subtitle_external_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *worked,vr_error *error);

typedef struct {
    char priority[16], available_at[64], created_at[64], job_id[37];
} vr_subtitle_cursor;

/* Visit a bounded page in scheduler order. Preserve the cursor across idle
 * polls so older supported jobs behind unsupported profiles are reachable. */
bool vr_subtitle_resident_tick(vr_db_pool *db,const vr_config *config,vr_subtitle_cursor *cursor,
    bool *worked,vr_error *error);

#endif
