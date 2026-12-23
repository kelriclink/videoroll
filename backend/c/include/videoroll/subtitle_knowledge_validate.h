#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_VALIDATE_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_VALIDATE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
/* Original typed Upsert + opt-in + validate only. Accepted inputs stop at
 * explicit 501 before config, credential access, inference or persistence.
 * Detail is a static string; no input/secret echoed. */
int vr_knowledge_upsert_validate(const char *body,size_t length,const atomic_bool *cancelled,
                                 const char **detail,bool *plain);
#endif
