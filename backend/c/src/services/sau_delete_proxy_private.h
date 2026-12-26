#ifndef VR_SAU_DELETE_PROXY_PRIVATE_H
#define VR_SAU_DELETE_PROXY_PRIVATE_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Separate private orchestrator role. Only locally pinned configured sidecar,
 * no generic caller URL/method. Response pointer is fixed immutable JSON. */
bool vr_sau_delete_proxy_origin(const vr_config *,uint16_t *);
unsigned int vr_sau_delete_proxy_call(const vr_config *,const char *,int64_t,
    const atomic_bool *,const char **);
int vr_sau_delete_proxy_h1_run(int,const vr_config *,const atomic_bool *,vr_error *);
/* Multipart proxy consumes borrowed input; owns returned successful JSON only. */
unsigned int vr_sau_import_proxy_call(const vr_config *,const char *,const char *,const char *,size_t,
    int64_t,const atomic_bool *,char **,const char **);
int vr_sau_import_proxy_h1_run(int,const vr_config *,const atomic_bool *,vr_error *);
#endif
