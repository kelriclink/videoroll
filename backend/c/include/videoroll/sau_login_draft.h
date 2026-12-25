#ifndef VIDEOROLL_SAU_LOGIN_DRAFT_H
#define VIDEOROLL_SAU_LOGIN_DRAFT_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Default-off synthetic gateway-only source. Rust gateway struct rejects
 * unknown or duplicate fields. Native admission remains the B98 engine. */
bool vr_sau_login_parse_draft(const char *,size_t,char *,size_t,size_t *);
unsigned int vr_sau_proxy_login_draft(const vr_config *,bool owned,const char *platform,const char *json,size_t length,const atomic_bool *,char **body);
#endif
