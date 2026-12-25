#ifndef VIDEOROLL_SUBTITLE_REQUEST_H
#define VIDEOROLL_SUBTITLE_REQUEST_H

#include "videoroll/db.h"
#include "videoroll/json.h"

#define VR_SUBTITLE_OVERRIDES_LIMIT (64U * 1024U)

typedef struct {
    vr_json_document *document;
    char task_id[37];
    const char *raw_key;
    const char *source_key;
    const char *final_key;
    const char *base_segments_key;
    char *after_render_publish_json;
    vr_json_value selective_indices;
    char *subtitle;
    char *render;
    bool explicit_profile;
    bool automatic;
    bool resume;
    bool after_render;
    bool explicit_publish;
    bool selective;
    bool standalone_invalid_base;
} vr_subtitle_request;

bool vr_subtitle_uuid(const char *input, size_t length, char output[37]);
bool vr_subtitle_nonblank(const char *text, size_t length);
bool vr_subtitle_read_request(const char *body, size_t length,
                              vr_subtitle_request *request, vr_error *error);
bool vr_subtitle_read_standalone_request(const char *body,size_t length,
                              vr_subtitle_request *request,vr_error *error);
void vr_subtitle_request_free(vr_subtitle_request *request);

bool vr_subtitle_resume_prepare(vr_db_transaction *tx, const char *root,
                                const vr_subtitle_request *request, char **plan,
                                vr_error *error);
bool vr_subtitle_retranslate_prepare(vr_db_transaction *tx, const char *root,
                                     const vr_subtitle_request *request,
                                     char **overrides, vr_error *error);
bool vr_subtitle_asset_digest(vr_db_transaction *tx, const char *root,
                              const char *task, const char *kind, const char *key,
                              char digest[65], vr_error *error);

bool vr_subtitle_validate_after_render_draft(const char *raw,size_t length,char **normalized,vr_error *);
#endif
