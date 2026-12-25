#ifndef VIDEOROLL_BILI_P2_SUBTITLE_REOPEN_DRAFT_H
#define VIDEOROLL_BILI_P2_SUBTITLE_REOPEN_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct {
    /* Private actual scheduler/runtime/DB ownership issuer is absent. No
     * request-provided proof or platform data. */
    bool (*current_actor)(void *,vr_db_pool *exact_db,const char *marker,vr_error *);
    void *context;
} vr_bili_p2_subtitle_reopen_operator;
typedef struct {size_t candidates,reopened,skipped;char unknown_publish[37],unknown_task[37],unknown_dubbing[37];} vr_bili_p2_subtitle_reopen_receipt;
typedef enum { VR_P2_SUBTITLE_REOPEN_HELD,VR_P2_SUBTITLE_REOPEN_OK,
    VR_P2_SUBTITLE_REOPEN_UNKNOWN_RETAINED } vr_bili_p2_subtitle_reopen_result;
/* Original per-candidate transactions. Receipt must be zero-initialized;
 * prior confirmed steps preserved on later failure. Ambiguous commit demands
 * reconciliation and actor stop, never retry blindly. No actual caller. */
vr_bili_p2_subtitle_reopen_result vr_bili_p2_subtitle_reopen_draft(vr_db_pool *,
    const char *marker,const vr_bili_p2_subtitle_reopen_operator *,int64_t limit,
    const atomic_bool *,vr_bili_p2_subtitle_reopen_receipt *,vr_error *);
#endif
