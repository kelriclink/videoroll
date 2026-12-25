#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_EXECUTION_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_EXECUTION_H
#include "videoroll/subtitle_knowledge_term.h"
#include <yyjson.h>
#include "videoroll/subtitle_diagnostic_route.h"
/* Owned effect evidence survives partial import and response allocation
 * failure. Unknown commit/local process ownership stops all further work.
 * No caller-supplied config, env key or loader. */
typedef struct {size_t commits;bool uncertain;} vr_knowledge_effects;
int vr_knowledge_item_execute(vr_db_pool *db,const char *body,size_t length,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,
    char id[37],const char **detail,vr_error *error);
int vr_knowledge_import_execute_rows(vr_db_pool *db,const char *format,yyjson_val *rows,
    const char *lang,size_t lang_n,const char *domain,size_t domain_n,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,
    yyjson_mut_doc **response,vr_error *error);
int vr_knowledge_rebuild_execute(vr_db_pool *db,const char *item_type,const char *status,int64_t limit,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,
    yyjson_mut_doc **response,vr_error *error);
int vr_knowledge_dictionary_execute_row(vr_db_pool *db,const vr_knowledge_term_row *row,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,
    char id[37],vr_error *error);
#endif
