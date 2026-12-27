#ifndef VIDEOROLL_TERMINAL_CLEANUP_FILE_H
#define VIDEOROLL_TERMINAL_CLEANUP_FILE_H
#include "videoroll/error.h"
#include <stdatomic.h>
#include <stdint.h>

/* A caller must hold the terminal task and reference locks throughout
 * removal. The function performs no database operation or authorization. */
typedef enum {
    VR_TERMINAL_FILE_REMOVED,
    VR_TERMINAL_FILE_MISSING,
    VR_TERMINAL_FILE_UNSAFE,
    VR_TERMINAL_FILE_FAILED,
    VR_TERMINAL_FILE_CANCELLED,
    VR_TERMINAL_FILE_ERROR
} vr_terminal_file_result;
/* The *_at variant operates beneath an already-opened storage directory. */
vr_terminal_file_result vr_terminal_remove_file_at(int rootfd,const char *key,
                                                   const atomic_bool *,uint64_t *released,vr_error *);
vr_terminal_file_result vr_terminal_remove_file(const char *storage_root,const char *key,
                                                const atomic_bool *,uint64_t *released,vr_error *);
#endif
