#ifndef VIDEOROLL_SUBTITLE_MODEL_PROXY_EXECUTION_H
#define VIDEOROLL_SUBTITLE_MODEL_PROXY_EXECUTION_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "videoroll/db.h"
/* Off-reactor Hugging Face connectivity check using supplied settings. */
int vr_subtitle_model_proxy_execute_snapshot(const char *body,size_t length,
    const char *saved_proxy,const atomic_bool *cancel,char **response,bool *plain);
/* Authenticated route. Reads the saved ASR proxy only if omitted or null. */
int vr_subtitle_model_proxy_diagnostic_run(vr_db_pool *,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain);
#endif
