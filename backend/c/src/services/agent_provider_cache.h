#ifndef VR_AGENT_PROVIDER_CACHE_H
#define VR_AGENT_PROVIDER_CACHE_H
#include "agent_tools_internal.h"
#include <libpq-fe.h>
typedef struct {
    PGconn *db;
    const vr_agent_job *job;
    uint64_t deadline;
    vr_error *error;
} at_session;
uint64_t at_now(void);
bool at_open(at_session *, const vr_agent_tools *, const vr_agent_job *, uint64_t, vr_error *);
bool at_live(at_session *);
bool at_begin(at_session *);
bool at_commit(at_session *);
bool at_exec(at_session *, const char *, int, const char *const *);
PGresult *at_sql(at_session *, const char *, int, const char *const *);
bool at_pause(at_session *, unsigned);
bool at_reserve_http(at_session *, const char *kind, unsigned limit);
typedef yyjson_doc *(*at_fetch)(at_session *, void *, double *);
yyjson_doc *at_cached(at_session *, const char *provider, const char *key, unsigned ttl, unsigned slots,
                      at_fetch fetch, void *context);
char *at_page_text(const char *, size_t, bool);
yyjson_doc *at_page(const vr_agent_tools *, const vr_agent_job *, yyjson_val *, uint64_t, vr_error *);
yyjson_doc *at_native_hits(at_session *, const char *, const char *);
#endif
