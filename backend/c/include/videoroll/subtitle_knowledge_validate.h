#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_VALIDATE_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_VALIDATE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
/* 200 means validation passed. No persistence or inference. */
int vr_knowledge_upsert_check(const char *,size_t,const atomic_bool *,const char **,bool *);
/* Original typed Upsert + opt-in + validate only. Accepted inputs stop at
 * explicit 501 before config, credential access, inference or persistence.
 * Detail is a static string; no input/secret echoed. */
int vr_knowledge_upsert_validate(const char *body,size_t length,const atomic_bool *cancelled,
                                 const char **detail,bool *plain);
/* Dormant import per-row planning after parse: 200 with an owned typed
 * projection (ready), 204 skip, 400 original row failure. No credentials,
 * model, transaction, or HTTP result. Caller frees *prepared. */
int vr_knowledge_import_prepare_row(const char *body,size_t length,const char *lang,size_t lang_len,
                                    const char *domain,size_t domain_len,const atomic_bool *cancelled,
                                    char **prepared,const char **detail);
#endif
