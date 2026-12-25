#ifndef VIDEOROLL_SUBTITLE_DICTIONARY_H
#define VIDEOROLL_SUBTITLE_DICTIONARY_H
#include "videoroll/db.h"
#include <pthread.h>
#include <stdatomic.h>
#include "videoroll/subtitle_knowledge_execution.h"

/* Read-only original dictionary management projections. */
bool vr_dictionary_sources(vr_db_pool *db, const char *enabled, const char *term,
                            const char *limit, char **response, vr_error *error);
bool vr_dictionary_entries(vr_db_pool *db, const char *const filters[8],
                            char **response, vr_error *error);
const char *vr_dictionary_presets(void);
/* Original opt-in update/delete subresource; returns HTTP status. */
int vr_dictionary_write(vr_db_pool *db,bool entry,bool deleting,const char *id,
                        const char *raw,size_t raw_length,char **response,
                        const char **detail,vr_error *error);
/* Original exact/fuzzy lookup updates usage and returns pre-increment rows. */
int vr_dictionary_lookup(vr_db_pool *db,const char *raw,size_t raw_length,
                         char **response,const char **detail,vr_error *error);
/* Partial promotion: DTO/gate/current entry, conservative locked no-key
 * OpenAI fallback only. Configured/unknown embedding paths remain 501;
 * no raw secret/URL projection, model or network. */
int vr_dictionary_promote_preflight(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,
                      const char *raw,size_t raw_length,char **response,vr_error *error);
/* Dormant B117 full row projection → B96 worker execution. Hard default-off
 * before parser/settings/DB; caller must qualify raw/auth/MIME/env snapshot. */
int vr_dictionary_promote_execute(vr_db_pool *db,const char *raw,size_t raw_length,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancelled,int64_t deadline,
    char **response,vr_error *error);
#endif
