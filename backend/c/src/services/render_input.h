#ifndef VR_RENDER_INPUT_H
#define VR_RENDER_INPUT_H

#include "render_profile_private.h"
#include "subtitle_language.h"
#include "videoroll/config.h"
#include "videoroll/native_subtitle_lease.h"
#include "videoroll/storage.h"
#include <sys/stat.h>

int vr_render_slot_limit(void);

enum { VR_RENDER_RAW, VR_RENDER_SRT, VR_RENDER_ASS, VR_RENDER_SEGMENTS, VR_RENDER_PREPARED,
       VR_RENDER_FINAL, VR_RENDER_INPUTS };

typedef struct {
    const char *key;
    const char *digest;
    char actual_digest[65];
    int fd;
    struct stat identity;
} vr_render_asset;

typedef struct {
    vr_db_result *rows;
    vr_dispatch_profile profile;
    vr_subtitle_language language;
    vr_render_asset assets[VR_RENDER_INPUTS];
    char *script;
    size_t script_size;
} vr_render_input;

typedef struct {
    char key[128],digest[65];
    vr_render_asset existing;
    vr_storage_new_stream *stream;
    const char *reconciliation_reason;
} vr_render_subtitle;

bool vr_render_subtitle_prepare(const vr_config *config,const vr_native_stage_lease *lease,
    const vr_render_input *input,vr_storage_digest_guard guard,void *context,
    vr_render_subtitle *subtitle,vr_error *error);
bool vr_render_subtitle_verify_existing(const vr_config *config,const vr_render_input *input,
    vr_render_subtitle *subtitle,vr_storage_digest_guard guard,void *context,vr_error *error);
void vr_render_subtitle_free(vr_render_subtitle *subtitle);

bool vr_render_input_load(vr_db_pool *db,const vr_config *config,const vr_native_stage_lease *lease,
    vr_storage_digest_guard guard,void *context,vr_render_input *input,vr_error *error);
bool vr_render_input_recheck(vr_db_transaction *tx,const vr_config *config,const vr_native_stage_lease *lease,
    const vr_render_input *input,vr_error *error);
bool vr_render_asset_verify(const vr_config *config,vr_render_asset *asset,const char *size_text,
    bool pinned,vr_storage_digest_guard guard,void *context,vr_error *error);
bool vr_render_asset_unchanged(const vr_config *config,const vr_render_asset *asset,vr_error *error);
void vr_render_input_free(vr_render_input *input);
/* Preserve validation errors while keeping database failures retryable as infrastructure. */
void vr_render_database_error(vr_error *error);
bool vr_register_workflow_asset(vr_db_transaction *tx,const vr_native_stage_lease *lease,
    const char *kind,const char *key,const char *sha,uint64_t size,vr_error *error);

#endif
