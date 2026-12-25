#ifndef VIDEOROLL_SUBTITLE_MODEL_PROXY_EXECUTION_H
#define VIDEOROLL_SUBTITLE_MODEL_PROXY_EXECUTION_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Off-reactor dormant direct HF GET probe. saved_proxy is trusted projected
 * model_download_proxy from original settings, used only when request
 * Option<String> is absent/null. Nonempty proxy is an explicit hold:
 * arbitrary proxy DNS/connect/credentials cannot reuse direct pinning.
 * No DB acquisition or route activation. */
int vr_subtitle_model_proxy_execute_snapshot(const char *body,size_t length,
    const char *saved_proxy,const atomic_bool *cancel,char **response,bool *plain);
#endif
