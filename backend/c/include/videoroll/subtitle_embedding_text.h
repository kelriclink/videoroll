#ifndef VR_SUBTITLE_EMBEDDING_TEXT_H
#define VR_SUBTITLE_EMBEDDING_TEXT_H
#include <stdbool.h>
#include <stddef.h>

#define VR_EMBEDDING_TEXT_MAX_BYTES (1024U*1024U)
#define VR_EMBEDDING_TEXT_MAX_ALIASES 4096U
typedef struct {const char *data;size_t length;} vr_embedding_text_span;
typedef struct {
    vr_embedding_text_span kind,term,translation,domain,title,content,description;
} vr_embedding_text_fields;
typedef enum {
    VR_EMBEDDING_ALIASES_CREATE, /* typed strings, original untrimmed */
    VR_EMBEDDING_ALIASES_REBUILD, /* non-string and trim-empty ignored, raw retained */
    VR_EMBEDDING_ALIASES_PROMOTE /* non-string ignored, trim then drop empty */
} vr_embedding_alias_policy;
/* Dormant pure text/hash only. Inputs are already selected caller fields;
 * non-string alias is represented by {NULL,0}. Other spans must be valid
 * UTF-8 (including embedded NUL), owned by the caller for this call.
 * Returns owned NUL-terminated text with explicit byte length and lower
 * SHA256 hex, even for empty text. False leaves outputs empty. */
bool vr_subtitle_embedding_text(const vr_embedding_text_fields *,
    const vr_embedding_text_span *aliases,size_t count,vr_embedding_alias_policy,
    char **text,size_t *length,char hash[65]);
#endif
