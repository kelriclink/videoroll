#ifndef VIDEOROLL_MODEL_PROVIDER_H
#define VIDEOROLL_MODEL_PROVIDER_H

#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>

/* Internal resolved settings only. Never serialize api_key. Caller supplies
 * original effective profile and provider catalog snapshots from app_settings. */
typedef struct {
    char *id, *endpoint, *model, *api_type, *api_key, *reasoning_effort;
    size_t api_key_length;
    double temperature;
    uint64_t max_output_tokens, context_window, timeout_seconds;
    unsigned max_retries;
    bool enable_thinking, fast_mode, agent_stream;
} vr_model_provider;

/* Original positive JSON-safe token limit; zero denotes absent/invalid. */
uint64_t vr_model_provider_positive_token(yyjson_val *value);
void vr_model_provider_clear(vr_model_provider *provider);
bool vr_model_provider_select(yyjson_val *profile, const char *provider_id,
                              const char *model_id, char **provider, char **model,
                              vr_error *error);
bool vr_model_provider_resolve(yyjson_val *profile, yyjson_val *catalog,
                               const char *provider_id, const char *model_id,
                               vr_model_provider *out, vr_error *error);
bool vr_model_provider_apply_openai_options(const vr_model_provider *provider,
                                             yyjson_mut_doc *doc, yyjson_mut_val *body,
                                             vr_error *error);
#endif
