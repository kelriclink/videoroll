#ifndef VIDEOROLL_TERMINAL_CLEANUP_STAGE_H
#define VIDEOROLL_TERMINAL_CLEANUP_STAGE_H
#include "videoroll/terminal_cleanup_file.h"
#include <stdatomic.h>
#include <stdbool.h>

/* A staged regular file remains recoverable until settled after DB commit.
 * The caller must hold the shared cleanup lease and appropriate DB locks. */
typedef struct {char name[160];bool moved;} vr_terminal_stage;
vr_terminal_file_result vr_terminal_stage_before(int rootfd,const char *owner,
    unsigned long long sequence,const char *key,const atomic_bool *cancel,
    vr_terminal_stage *stage,uint64_t *released,int64_t updated_us,vr_error *error);
vr_terminal_file_result vr_terminal_stage_file(int rootfd,const char *owner,
    unsigned long long sequence,const char *key,const atomic_bool *cancel,
    vr_terminal_stage *stage,uint64_t *released,vr_error *error);
/* Recheck the journal, original parent identity and empty original name
 * immediately before committing the caller's database transaction. */
bool vr_terminal_stage_verify(int rootfd,const vr_terminal_stage *stage,vr_error *error);
bool vr_terminal_stage_verify_before(int rootfd,const vr_terminal_stage *stage,int64_t updated_us,vr_error *error);
/* After a failed/uncertain transaction restore=true; after a confirmed
 * commit restore=false. Never replaces an existing original path. */
bool vr_terminal_stage_settle(int rootfd,vr_terminal_stage *stage,bool restore,vr_error *error);
/* Restore every surviving staged file before reading cleanup candidates.
 * Guard is called before each entry and must confirm lease ownership. */
typedef bool (*vr_terminal_stage_guard)(void *,vr_error *);
bool vr_terminal_stage_recover(int rootfd,const atomic_bool *cancel,
    vr_terminal_stage_guard guard,void *context,vr_error *error);
#endif
