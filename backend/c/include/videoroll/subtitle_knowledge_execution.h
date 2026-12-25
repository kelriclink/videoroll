#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_EXECUTION_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_EXECUTION_H
#include "videoroll/subtitle_knowledge_term.h"
#include <yyjson.h>
/* Dormant worker-only full durable source candidates. No route registration;
 * both unqualified compile definitions are absent from normal targets.
 * Caller owns trusted ingress/auth, bounded request and env-key snapshot,
 * isolated DB lease policy and deadline. Never retry an uncertain commit. */
int vr_knowledge_item_execute(vr_db_pool *db,const char *body,size_t length,
    const char *configured_env_key,const atomic_bool *cancel,int64_t deadline,
    char id[37],const char **detail,vr_error *error);
int vr_knowledge_import_execute_rows(vr_db_pool *db,const char *format,yyjson_val *rows,
    const char *lang,size_t lang_n,const char *domain,size_t domain_n,
    const char *configured_env_key,const atomic_bool *cancel,int64_t deadline,
    yyjson_mut_doc **response,vr_error *error);
int vr_knowledge_rebuild_execute(vr_db_pool *db,const char *item_type,const char *status,int64_t limit,
    const char *configured_env_key,const atomic_bool *cancel,int64_t deadline,
    yyjson_mut_doc **response,vr_error *error);
int vr_knowledge_dictionary_execute_row(vr_db_pool *db,const vr_knowledge_term_row *row,
    const char *configured_env_key,const atomic_bool *cancel,int64_t deadline,
    char id[37],vr_error *error);
#endif
