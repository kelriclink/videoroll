#ifndef VR_QUEUE_LIMITS_H
#define VR_QUEUE_LIMITS_H

#include "videoroll/json.h"

/* Rust i64::from_str accepts an optional sign, not whitespace. Leading
 * zeroes do not count towards a separate string-length limit. */
static inline bool vr_queue_parse_i64(const char *s,size_t n,int64_t *out) {
    if (!s || !n) return false;
    size_t i=0;bool negative=s[0]=='-';
    if (negative || s[0]=='+') i++;
    if (i==n) return false;
    uint64_t max=negative?(uint64_t)INT64_MAX+1U:INT64_MAX,acc=0;
    for (;i<n;i++) {
        if (s[i]<'0' || s[i]>'9') return false;
        unsigned digit=(unsigned)(s[i]-'0');
        if (acc>(max-digit)/10U) return false;
        acc=acc*10U+digit;
    }
    *out=negative?(acc==(uint64_t)INT64_MAX+1U?INT64_MIN:-(int64_t)acc):(int64_t)acc;
    return true;
}

/* Keep the scheduler and the queue snapshot on the same limit. */
static inline int64_t vr_queue_download_limit(const vr_json_document *doc) {
    vr_json_value value=vr_json_object_get_value(doc,vr_json_root_value(doc),"max_concurrent");
    int64_t n=2,parsed;
    const char *s;size_t length;
    if (vr_json_value_i64(doc,value,&parsed) ||
        (vr_json_value_is_string(doc,value,&s,&length) && vr_queue_parse_i64(s,length,&parsed))) n=parsed;
    return n<1?1:n>16?16:n;
}

#endif
