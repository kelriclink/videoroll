#ifndef VR_AGENT_TOOLS_INTERNAL_H
#define VR_AGENT_TOOLS_INTERNAL_H
#include "videoroll/agent_tools.h"
#include <stdlib.h>
#include <string.h>
static inline const char *at_string(yyjson_val *v) {
    const char *s = yyjson_get_str(v);
    return s && strlen(s) == yyjson_get_len(v) ? s : NULL;
}
static inline const char *at_text(yyjson_val *v, const char *key) {
    const char *s = at_string(yyjson_obj_get(v, key));
    return s ? s : "";
}
static inline yyjson_doc *at_finish(yyjson_mut_doc *d, yyjson_mut_val *v) {
    if (v)
        yyjson_mut_doc_set_root(d, v);
    yyjson_doc *r = v ? yyjson_mut_doc_imut_copy(d, NULL) : NULL;
    yyjson_mut_doc_free(d);
    return r;
}
static inline yyjson_doc *at_read(const char *s) { return s ? yyjson_read(s, strlen(s), 0) : NULL; }
size_t at_cut(const char *s, size_t limit);
char *at_lower(const char *s);
yyjson_doc *at_serde(const char *s, size_t n);
bool at_digest(const void *s, size_t n, char out[65]);
#endif
