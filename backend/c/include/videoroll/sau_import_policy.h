#ifndef VIDEOROLL_SAU_IMPORT_POLICY_H
#define VIDEOROLL_SAU_IMPORT_POLICY_H
#include <stddef.h>
typedef enum {
    VR_SAU_IMPORT_OK=0, VR_SAU_IMPORT_TOO_LARGE, VR_SAU_IMPORT_INVALID_JSON,
    VR_SAU_IMPORT_ROOT_OBJECT, VR_SAU_IMPORT_COOKIES_ARRAY, VR_SAU_IMPORT_ORIGINS_ARRAY
} vr_sau_import_result;
/* Dormant shape validator. No canonical credential string, no storage or
 * output of input, no runtime. Only synthetic input is permitted in tests. */
vr_sau_import_result vr_sau_import_shape(const unsigned char *bytes,size_t length);
const char *vr_sau_import_error(vr_sau_import_result result);
#endif
