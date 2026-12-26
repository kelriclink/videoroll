#ifndef VIDEOROLL_SUBTITLE_ASR_EXECUTION_H
#define VIDEOROLL_SUBTITLE_ASR_EXECUTION_H
#include "videoroll/subtitle_asr_test.h"
#include <yyjson.h>
#include "videoroll/db.h"
int vr_asr_diagnostic_run(vr_db_pool *db, vr_asr_test_kind kind, const char *body, size_t length,
                          const atomic_bool *cancel, char **response, bool *plain);
/* Off-reactor execution. Caller supplies independently
 * qualified original subtitle.asr snapshot, original settings view, and
 * configured env key. A test base override is held; no local fixture bypass.
 */
int vr_subtitle_asr_execute_snapshot(vr_asr_test_kind kind,const char *body,size_t length,
    yyjson_val *stored,yyjson_val *projected,const char *configured_env_key,
    const char *configured_test_base,const atomic_bool *cancel,char **response,bool *plain);
#endif
