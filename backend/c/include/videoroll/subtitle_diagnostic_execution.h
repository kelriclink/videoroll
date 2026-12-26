#ifndef VIDEOROLL_SUBTITLE_DIAGNOSTIC_EXECUTION_H
#define VIDEOROLL_SUBTITLE_DIAGNOSTIC_EXECUTION_H
#include "videoroll/translate_test.h"
#include "videoroll/subtitle_embedding_test.h"
#include <pthread.h>
#include <stdatomic.h>

int vr_embedding_diagnostic_run(vr_db_pool *, const char *, size_t, const atomic_bool *, char **, bool *);
/* Off-reactor worker execution from one qualified snapshot. Caller must
 * release DB lane before invoking.
 * These entrypoints refuse all provider execution in normal builds.
 * Snapshot acquisition/auth/ingress/credential admission is a separate hold. */
bool vr_translate_test_execute_snapshot(vr_db_pool *database,pthread_mutex_t *db_lane,
    const vr_translate_test_input *input,yyjson_val *settings,yyjson_val *profile,
    yyjson_val *catalog,const char *index_endpoint,const atomic_bool *cancel,
    yyjson_mut_doc **response,vr_error *error);
bool vr_embedding_test_execute_snapshot(const vr_embedding_test_input *input,
    yyjson_val *raw_settings,const char *configured_env_key,const atomic_bool *cancel,
    yyjson_mut_doc **response,vr_error *error);
#endif
