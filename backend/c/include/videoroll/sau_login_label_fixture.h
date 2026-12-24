#ifndef VIDEOROLL_SAU_LOGIN_LABEL_FIXTURE_H
#define VIDEOROLL_SAU_LOGIN_LABEL_FIXTURE_H
#include <stdbool.h>

/* Dormant hypothetical display labels only. No login, account, process,
 * polling, cancellation, verification, credential, persistence or route.
 * Even the original success message is strictly fictional, not evidence. */
typedef enum {
    VR_SAU_LOGIN_LABEL_TIMEOUT,
    VR_SAU_LOGIN_LABEL_CANCELED,
    VR_SAU_LOGIN_LABEL_STATE_UNAVAILABLE,
    VR_SAU_LOGIN_LABEL_OK,
    VR_SAU_LOGIN_LABEL_NONZERO,
    VR_SAU_LOGIN_LABEL_WAIT_ERROR
} vr_sau_login_label_observation;
int vr_sau_login_label_fixture(vr_sau_login_label_observation observation,
    bool secondary_ok,const char **status,const char **message);
#endif
