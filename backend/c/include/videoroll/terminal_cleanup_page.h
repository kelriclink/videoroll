#ifndef VIDEOROLL_TERMINAL_CLEANUP_PAGE_H
#define VIDEOROLL_TERMINAL_CLEANUP_PAGE_H
#include "videoroll/db.h"
#include <stdatomic.h>
#define VR_TERMINAL_CLEANUP_PAGE_SIZE 128U

/* Keyset ordered snapshot. A selected row still requires fresh transactional
 * status, reference and filesystem checks before deletion. */
typedef struct {char id[37],updated[80];bool has_rows;} vr_terminal_cleanup_page_row;
typedef struct {size_t count;vr_terminal_cleanup_page_row rows[VR_TERMINAL_CLEANUP_PAGE_SIZE];} vr_terminal_cleanup_page;
bool vr_terminal_cleanup_page_read(vr_db_pool *,const char *after_time,const char *after_id,
                                   const atomic_bool *,vr_terminal_cleanup_page *,vr_error *);
#endif
