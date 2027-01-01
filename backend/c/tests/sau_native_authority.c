#define _POSIX_C_SOURCE 200809L
#include "../src/services/sau_native_runtime.h"
#include <assert.h>
#include <stdlib.h>
int main(void){
    assert(!vr_sau_runtime_current());
    assert(!vr_sau_runtime_marker(NULL));
    assert(!setenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK","true",1));
    assert(!setenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN","true",1));
    assert(!setenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH","true",1));
    /* Even all opt-in flags and a valid actor-shaped UUID cannot mint the
     * worker's private namespace/UID/flock/reaper capability. */
    assert(!vr_sau_runtime_current());
    assert(!vr_sau_runtime_marker("00000000-0000-4000-8000-000000000001"));
    return 0;
}
