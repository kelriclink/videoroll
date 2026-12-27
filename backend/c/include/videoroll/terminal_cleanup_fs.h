#ifndef VIDEOROLL_TERMINAL_CLEANUP_FS_H
#define VIDEOROLL_TERMINAL_CLEANUP_FS_H
#include "videoroll/terminal_cleanup_plan.h"
#include <stdatomic.h>

/* Zero-initialize output and clear it before reuse. Read-only orphan scan.
 * All returned keys are owned by the caller and
 * still require a locked database plan before any filesystem mutation. */
typedef struct {size_t count;char *keys[VR_CLEANUP_KEYS];} vr_terminal_orphans;
bool vr_terminal_orphans_scan_at(int rootfd,const char *task,
                                 const atomic_bool *,vr_terminal_orphans *,vr_error *);
bool vr_terminal_orphans_scan(const char *storage_root,const char *task,
                              const atomic_bool *,vr_terminal_orphans *,vr_error *);
void vr_terminal_orphans_clear(vr_terminal_orphans *);
#endif
