#ifndef VIDEOROLL_SAU_CONFIG_POLICY_H
#define VIDEOROLL_SAU_CONFIG_POLICY_H
#include <stdbool.h>
#include <stddef.h>
/* Dormant pure validation, no environment, credentials, DB or browser access.
 * NULL denotes absent. Non-NULL text is valid UTF-8, NUL-terminated input.
 * Successful display/browser URL pointers borrow the caller or static default.
 */
typedef enum {
    VR_SAU_CONFIG_OK=0, VR_SAU_CONFIG_BAD_TIMEOUT, VR_SAU_CONFIG_BAD_DISPLAY_URL
} vr_sau_config_result;
typedef struct {double timeout_seconds;const char *display,*browser_url;} vr_sau_login_config;
bool vr_sau_account_name(const char *raw,size_t length,char out[65]);
vr_sau_config_result vr_sau_login_config_validate(const char *timeout,const char *display,
    const char *browser_url,vr_sau_login_config *out);
#endif
