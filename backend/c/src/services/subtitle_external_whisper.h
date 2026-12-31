#ifndef VR_SUBTITLE_EXTERNAL_WHISPER_H
#define VR_SUBTITLE_EXTERNAL_WHISPER_H

#include "videoroll/config.h"
#include "videoroll/native_subtitle_lease.h"
#include "videoroll/db.h"
#include "videoroll/storage.h"
#include <yyjson.h>
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"

#define VR_ASR_CONNECTION_ERROR "ASR connection unavailable"
#define VR_EXTERNAL_WHISPER_BODY_MAX (12U*1024U*1024U)

typedef enum { VR_ASR_EXTERNAL, VR_ASR_GROQ, VR_ASR_CF, VR_ASR_CUDA, VR_ASR_OV, VR_ASR_GENERIC } vr_asr_backend;

typedef struct {
    vr_asr_backend backend;
    const char *engine;
    bool automatic;
    yyjson_val *local;
    double window, overlap, start, total;
    const char *endpoint,*model,*language,*secret;
    yyjson_val *options;
} vr_external_whisper;

/* NULL model selects the provider-wide scope. Zero delay checks admission;
 * a positive delay extends (never shortens) the durable gate. */
bool vr_subtitle_cooldown(vr_db_pool *db,const char *kind,const char *endpoint,const char *model,
    unsigned seconds,long status,vr_error *error);
char *vr_external_whisper_url(const char *base,vr_error *error);
bool vr_external_whisper_request(const vr_config *config,vr_db_pool *db,const char *task,
    const vr_external_whisper *provider,int wav,uint64_t bytes,vr_storage_digest_guard guard,
    void *context,yyjson_doc **response,vr_error *error);

bool vr_subtitle_chat_request(vr_db_pool *db,const vr_native_subtitle_lease *lease,const vr_model_provider *provider,
    const char *operation,const char *payload,vr_storage_digest_guard guard,void *ctx,
    vr_model_result *result,vr_error *e);
#endif
