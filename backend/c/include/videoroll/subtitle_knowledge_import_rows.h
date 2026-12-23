#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_IMPORT_ROWS_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_IMPORT_ROWS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
/* Pure original CSV/SRT parse stage. On 200, optionally return JSON rows;
 * caller frees rows_json. No model/persistence. NULL rows_json validates
 * and counts only; a 200 here is never an import HTTP success. */
int vr_knowledge_import_rows(const char *format,const char *filename,
                              const char *raw,size_t length,
                              const char *lang,size_t lang_len,const char *domain,size_t domain_len,
                              const atomic_bool *cancelled,char **rows_json,size_t *count,const char **detail);
#endif
