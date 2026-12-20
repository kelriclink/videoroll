#include "videoroll/curl_runtime.h"

#include <curl/curl.h>
#include <pthread.h>

static pthread_once_t initialization_once = PTHREAD_ONCE_INIT;
static CURLcode initialization_result = CURLE_FAILED_INIT;

static void initialize_curl(void) {
    initialization_result = curl_global_init(CURL_GLOBAL_DEFAULT);
}

bool vr_curl_runtime_init(vr_error *error) {
    if (pthread_once(&initialization_once, initialize_curl) != 0 ||
        initialization_result != CURLE_OK) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "network client is unavailable");
        return false;
    }
    vr_error_clear(error);
    return true;
}
