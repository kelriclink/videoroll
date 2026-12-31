#ifndef VIDEOROLL_SOCIAL_ACCOUNTS_H
#define VIDEOROLL_SOCIAL_ACCOUNTS_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Fixed SAU accounts GET; caller owns body. Returns HTTP status. */
unsigned int vr_social_accounts_get(const vr_config *config, const char *platform,
                                    const atomic_bool *cancelled, char **body);
/* Fixed authenticated POST to an explicitly qualified local login owner.
 * The caller supplies the already validated gateway name and platform. */
unsigned int vr_social_login_session_start(const vr_config *,const char *platform,const char *name,size_t length,
        const atomic_bool *,char **body);
/* Fixed SAU login-sessions GET by canonical lowercase UUID only. */
unsigned int vr_social_login_session_get(const vr_config *config, const char *session_id,
                                         const atomic_bool *cancelled, char **body);
/* Fixed SAU login-sessions DELETE by canonical lowercase UUID only. */
unsigned int vr_social_login_session_cancel(const vr_config *config, const char *session_id,
                                            const atomic_bool *cancelled, char **body);
/* Sends bounded multipart credential bytes to the configured SAU owner.
 * Callers retain ownership of the input spans and must clear them. */
unsigned int vr_social_account_import(const vr_config *,const char *platform,
    const char *name,size_t name_len,const unsigned char *state,size_t length,
    const atomic_bool *cancelled,char **body);
/* Fixed POST to the configured SAU service, with an empty body. */
unsigned int vr_social_account_check(const vr_config *config, const char *account_id,
                                     const atomic_bool *cancelled, char **body);
/* Fixed SAU account DELETE; canonical lowercase UUID, no body/query. The
 * HTTP write adapter remains hard-disabled until raw ingress qualification. */
unsigned int vr_social_account_delete(const vr_config *config,const char *account_id,
                                      const atomic_bool *cancelled,char **body);
/* Fixed SAU health GET; caller owns body, not orchestrator readiness. */
unsigned int vr_social_health_get(const vr_config *config, const atomic_bool *cancelled, char **body);
/* Single local POST. No redirect, proxy or application retry. Returns the raw
 * success status and exact bytes, or zero on uncertain delivery. */
unsigned vr_social_publish_post_once(void *config, const char *path,
    const char *body, size_t length, char *reply, size_t capacity, size_t *written);
#endif
