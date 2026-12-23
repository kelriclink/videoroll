#ifndef VIDEOROLL_SOCIAL_ACCOUNTS_H
#define VIDEOROLL_SOCIAL_ACCOUNTS_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Fixed SAU accounts GET; caller owns body. Returns HTTP status. */
unsigned int vr_social_accounts_get(const vr_config *config, const char *platform,
                                    const atomic_bool *cancelled, char **body);
#endif
