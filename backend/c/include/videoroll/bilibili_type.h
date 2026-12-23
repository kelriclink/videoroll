#ifndef VIDEOROLL_BILIBILI_TYPE_H
#define VIDEOROLL_BILIBILI_TYPE_H

#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Pure category recommendation stages; no provider resolution, I/O, credentials
 * or usage persistence. The caller supplies the resolved model and raw Bili
 * response and must use the same snapshot when validating the AI result. */
typedef struct vr_bili_type_context vr_bili_type_context;
typedef struct {
    const char *model;
    const char *api_type;
    bool fast_mode;
    const char *reasoning_effort;
    bool has_output_limit;
    uint64_t output_limit;
} vr_bili_type_model;

bool vr_bili_type_prepare(const char *partition_json,size_t partition_length,
                         const char *task_summary,size_t summary_length,
                         const char *request_text,size_t text_length,
                         const vr_bili_type_model *model,
                         vr_bili_type_context **context,char **request,vr_error *error);
/* false means a local internal error; on upstream unavailability returns the
 * original soft-failure DTO. content_json is the assistant message string. */
bool vr_bili_type_choose(const vr_bili_type_context *context,
                        bool model_available,const char *content_json,
                        size_t content_length,char **response,vr_error *error);
void vr_bili_type_context_free(vr_bili_type_context *context);
#endif
