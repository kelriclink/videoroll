#ifndef VIDEOROLL_SAU_ACCOUNT_WRITE_DRAFT_H
#define VIDEOROLL_SAU_ACCOUNT_WRITE_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/sau_canonical_policy.h"
#include <stdatomic.h>
/* Noninstallable default-off fixture-only API. Borrowed sensitive spans
 * must be cleared by their owner. No production HTTP/Worker caller. */
vr_sau_canonical_result vr_sau_account_write_secret(const unsigned char *,size_t,char **,size_t *);
unsigned int vr_sau_proxy_import_draft(const vr_config *,bool owned,const char *,const char *,size_t,const unsigned char *,size_t,const atomic_bool *,char **);
unsigned int vr_sau_proxy_check_draft(const vr_config *,bool owned,const char *,const atomic_bool *,char **);
unsigned int vr_sau_native_import_draft(vr_db_pool *,bool enabled,const char *marker,const char *platform,const char *name,size_t name_len,const unsigned char *,size_t,const atomic_bool *,char **body);
unsigned int vr_sau_native_recheck_draft(vr_db_pool *,bool enabled,const char *marker,const char *id,const atomic_bool *,char **body);
typedef struct {
    const char *name;size_t name_len;
    const unsigned char *file;size_t file_len;
} vr_sau_import_fields_draft;
int vr_sau_parse_import_fields_draft(const char *boundary,const char *body,size_t length,
    const atomic_bool *,vr_sau_import_fields_draft *);
#endif
