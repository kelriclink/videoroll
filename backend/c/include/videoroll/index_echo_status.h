#ifndef VIDEOROLL_INDEX_ECHO_STATUS_H
#define VIDEOROLL_INDEX_ECHO_STATUS_H
#include "videoroll/db.h"
#include "videoroll/json.h"
#include <stdatomic.h>
/* Native status DTO only; caller owns returned document. No unit control. */
bool vr_index_echo_status(vr_db_pool *, const atomic_bool *, vr_json_document **, vr_error *);
char *vr_worker_unit_state(bool alternate,const atomic_bool *flag);
#endif
