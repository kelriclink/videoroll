#ifndef VIDEOROLL_SAU_CHECK_LABEL_FIXTURE_H
#define VIDEOROLL_SAU_CHECK_LABEL_FIXTURE_H
#include <stdbool.h>

/* Dormant fictional post-observation labels only. No account/ID/cookie,
 * credential, provider, browser/login/process execution, real verification,
 * materialization, DB/transport, admission or route. Labels are hypothetical. */
typedef enum {
    VR_SAU_LABEL_OBSERVED_OK,
    VR_SAU_LABEL_OBSERVED_NONZERO,
    VR_SAU_LABEL_OBSERVED_TIMEOUT,
    VR_SAU_LABEL_OBSERVED_WAIT_ERROR
} vr_sau_check_label_observation;
/* secondary_ok is an invented boolean outcome, used only for observed OK.
 * Returned strings are static original display labels, not actual evidence. */
int vr_sau_check_label_fixture(vr_sau_check_label_observation observation,
    bool secondary_ok,const char **status,const char **message);
#endif
