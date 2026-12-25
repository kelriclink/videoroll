#ifndef VIDEOROLL_SAU_CHECK_PROCESS_DRAFT_H
#define VIDEOROLL_SAU_CHECK_PROCESS_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/types.h>
typedef struct vr_sau_check_process vr_sau_check_process;
typedef struct {
    int executable,cwd,cookies,lock;
    struct stat es,ds,cs,ls;
    unsigned timeout_ms;
} vr_sau_check_runtime;
typedef struct {
    bool (*prepare)(void *,vr_sau_check_runtime *,vr_error *);
    bool (*current_runtime)(void *,const vr_sau_check_runtime *,vr_error *);
    bool (*release_runtime)(void *,vr_sau_check_runtime *,vr_error *);
    bool (*claim_reaper)(void *,const char *,void **,vr_error *);
    bool (*current_reaper)(void *,void *,const char *,vr_error *);
    void (*release_reaper)(void *,void *);
    bool (*attach_parked)(void *,pid_t,const char *,vr_error *);
    bool (*prove_terminal)(void *,pid_t,const char *,vr_error *);
    void *context;
} vr_sau_check_process_operator;
typedef enum { VR_SAU_CHECK_HELD,VR_SAU_CHECK_EMPTY,VR_SAU_CHECK_SKIPPED,
    VR_SAU_CHECK_SETTLED,VR_SAU_CHECK_SETTLED_RETAINED,VR_SAU_CHECK_UNKNOWN_RETAINED } vr_sau_check_process_result;
/* Private authority issuer deliberately absent. An existing retained owner
 * is never overwritten, runtime/context must survive any retained outcome. */
vr_sau_check_process_result vr_sau_check_process_tick_draft(vr_db_pool *,
    const vr_sau_check_process_operator *,const atomic_bool *,vr_sau_check_process **,vr_error *);
#endif
