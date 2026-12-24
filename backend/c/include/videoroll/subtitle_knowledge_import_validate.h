#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_IMPORT_VALIDATE_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_IMPORT_VALIDATE_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#define VR_KNOWLEDGE_IMPORT_FILE_MAX (5U*1024U*1024U)
#define VR_KNOWLEDGE_IMPORT_BODY_MAX (VR_KNOWLEDGE_IMPORT_FILE_MAX+16U*1024U)
/* Bounded multipart + exact no-effect receipts only. Whole batch holds
 * if any row requires create. No file/config/provider/DB access.
 * Caller owns *response on 200; detail is static on error. */
int vr_knowledge_import_validate(const char *boundary,const char *body,size_t length,
                                  const atomic_bool *cancelled,char **response,const char **detail);
#endif
