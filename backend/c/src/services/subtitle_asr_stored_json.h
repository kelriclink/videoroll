#ifndef VR_SUBTITLE_ASR_STORED_JSON_H
#define VR_SUBTITLE_ASR_STORED_JSON_H

#include "videoroll/json.h"

/* SQLx decodes all of the saved JSONB into serde_json::Value before view(),
 * including ignored fields. Its default recursion limit allows at most 127
 * simultaneously open object/array containers. Retain yyjson syntax checks
 * and the existing byte cap; this local read guard is not a general parser. */
static inline bool vr_asr_stored_json_parse(const char *raw, size_t length, size_t max_bytes,
                                           vr_json_document **document, vr_error *error) {
    if (!document || !raw || !length || length > max_bytes)
        return vr_json_parse(raw,length,max_bytes,document,error);
    *document=NULL;
    unsigned depth=0;
    bool quoted=false,escaped=false;
    for (size_t i=0;i<length;++i) {
        const char c=raw[i];
        if (quoted) {
            if (escaped) escaped=false;
            else if (c=='\\') escaped=true;
            else if (c=='"') quoted=false;
        } else if (c=='"') quoted=true;
        else if (c=='{' || c=='[') {
            if (++depth>127U) goto invalid;
        } else if (c=='}' || c==']') {
            if (!depth) goto invalid;
            --depth;
        }
    }
    if (depth || quoted || escaped) goto invalid;
    return vr_json_parse(raw,length,max_bytes,document,error);
invalid:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid saved ASR JSON structure or nesting depth");
    return false;
}

#endif
