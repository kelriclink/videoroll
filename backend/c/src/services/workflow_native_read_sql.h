#ifndef WORKFLOW_NATIVE_READ_SQL_H
#define WORKFLOW_NATIVE_READ_SQL_H
#include <stdbool.h>
#include <stddef.h>
/* Pure existing SQL projection accessors, no DB/authority grant. */
const char *vr_workflow_detail_projection_sql(void);
const char *vr_workflow_list_projection_sql(void);
const char *vr_workflow_event_projection_sql(void);
bool vr_workflow_jobs_projection_sql(char *,size_t);
#endif
