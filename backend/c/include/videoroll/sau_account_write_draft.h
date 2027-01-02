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
#endif
