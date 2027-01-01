#ifndef VR_SAU_NATIVE_RUNTIME_H
#define VR_SAU_NATIVE_RUNTIME_H
#include <stdbool.h>
/* This is a private in-process capability, minted only by the dedicated
 * CLI worker after pinning the service UID, namespaces, runtime and flock.
 * Environment variables and HTTP inputs cannot mint it. */
#ifdef VR_SAU_NATIVE_RUNTIME
bool vr_sau_runtime_current(void);
bool vr_sau_runtime_marker(const char *marker);
int vr_sau_native_worker_main(bool resident);
#else
static inline bool vr_sau_runtime_current(void){return false;}
static inline bool vr_sau_runtime_marker(const char *marker){(void)marker;return false;}
#endif
#endif
