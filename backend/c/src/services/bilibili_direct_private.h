#ifndef VIDEOROLL_BILIBILI_DIRECT_PRIVATE_H
#define VIDEOROLL_BILIBILI_DIRECT_PRIVATE_H

#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/publish_prepared_admission.h"
#include <yyjson.h>

#define VR_BILI_DIRECT_BODY_MAX (2U * 1024U * 1024U)

typedef struct { const char *s; size_t n; } vr_bili_text;
typedef struct { vr_bili_text kind, key; } vr_bili_media_ref;
typedef struct { vr_bili_media_ref video; vr_bili_text title; } vr_bili_media_part;
typedef struct {
    vr_bili_media_ref video, cover;
    vr_bili_media_part parts[2];
    size_t part_count;
    bool has_cover;
} vr_bili_direct_media;

/* Structural decoding must finish before any business checks. The parsed views
 * borrow from the request document. Only the first two parts need storage. */
int vr_bili_direct_media_parse(yyjson_val *video, yyjson_val *parts, yyjson_val *cover,
    bool sequences, vr_bili_direct_media *media);
int vr_bili_direct_media_plan_build(const vr_bili_direct_media *media, vr_bili_text mode,
    char **json, vr_error *error);

int vr_bili_direct_prepare_auto(vr_db_pool *,const vr_config *,const char *,size_t,
    const atomic_bool *,vr_bili_direct_candidate *,const char **,vr_error *);
int vr_bili_direct_prepare_v1(vr_db_pool *, const vr_config *, const char *, size_t,
    const atomic_bool *, vr_bili_direct_candidate *, bool *, vr_error *);
int vr_bili_prepared_credential_fingerprint_v1(vr_db_pool *, const vr_config *,
    const char *, bool *, char [65], vr_error *);
/* Prepared values borrow from candidate and plan; caller frees parts_json. */
bool vr_bili_direct_project(const vr_bili_direct_candidate *, const vr_config *,
    yyjson_doc *, vr_bili_prepared_publish *, char **parts_json);
int vr_publish_review_ensure_approved_v1(vr_db_pool *, const char *, const char *,
    const char *, const atomic_bool *, vr_error *);

/* Called only after the ordinary YouTube stage and its input snapshot are locked. */
int vr_bili_youtube_bind_tx(vr_db_transaction *,const vr_bili_prepared_publish *,const char *,
    const atomic_bool *,vr_error *);
#endif
