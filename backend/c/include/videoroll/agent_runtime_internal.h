#ifndef VIDEOROLL_AGENT_RUNTIME_INTERNAL_H
#define VIDEOROLL_AGENT_RUNTIME_INTERNAL_H
#include "videoroll/agent_runtime.h"
#include <string.h>

static inline bool agent_error(vr_error *e, vr_error_code c, const char *s) {
    vr_error_set(e, c, "%s", s);
    return false;
}
static inline bool agent_oom(vr_error *e) {
    return agent_error(e, VR_ERROR_OUT_OF_MEMORY, "research allocation failed");
}
static inline bool agent_unavailable(vr_error *e, const char *s) {
    return agent_error(e, VR_ERROR_UNAVAILABLE, s);
}
static inline bool agent_conflict(vr_error *e) {
    return agent_error(e, VR_ERROR_CONFLICT, "research lease or run identity changed");
}
static inline yyjson_val *field(yyjson_val *v, const char *k) { return yyjson_obj_get(v, k); }
static inline const char *text(yyjson_val *v) {
    const char *s = yyjson_get_str(v);
    return s && strlen(s) == yyjson_get_len(v) ? s : NULL;
}
static inline yyjson_doc *agent_copy(yyjson_val *v) {
    size_t n = 0;
    char *s = yyjson_val_write(v, 0, &n);
    yyjson_doc *d = s ? yyjson_read(s, n, 0) : NULL;
    free(s);
    return d;
}
static inline bool agent_put(yyjson_mut_doc *d, yyjson_mut_val *o, const char *k, yyjson_mut_val *v) {
    return v && yyjson_mut_obj_put(o, yyjson_mut_str(d, k), v);
}
bool vr_agent_begin_run(const vr_agent_runtime *, const char *, vr_agent_run *, yyjson_doc **cached,
                        yyjson_mut_doc **checkpoint, vr_error *);
bool vr_agent_save(const vr_agent_runtime *, const vr_agent_run *, yyjson_mut_doc *checkpoint, bool progress,
                   yyjson_val *result, yyjson_val *documents, vr_error *);
bool vr_agent_fail(const vr_agent_runtime *, const vr_agent_run *, bool conflict, vr_error *);

bool vr_agent_remaining(const vr_agent_runtime *, const vr_agent_run *, uint64_t *, vr_error *);
#endif
