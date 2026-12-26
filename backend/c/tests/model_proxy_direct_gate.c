/* No credentials or actual provider calls: every tested path is rejected
 * before transport. Requires VR_WITH_MODEL_PROXY_PROVIDER_TESTS=ON. */
#include "videoroll/subtitle_model_proxy_execution.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static void check(const char *body,const char *saved,int code,const char *contains) {
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);
    char *reply=NULL; bool plain=false;
    assert(vr_subtitle_model_proxy_execute_snapshot(body,strlen(body),saved,&cancelled,&reply,&plain)==code);
    assert(reply&&!plain&&strstr(reply,contains));
    free(reply);
}

int main(void) {
    /* Rust rejects this host before consulting persisted settings. */
    check("{\"url\":\"https://example.invalid/\"}",NULL,200,"model proxy test URL must be an HTTP(S) huggingface.co URL");
    check("{\"url\":\"https://example.invalid/\",\"proxy\":\"\"}",NULL,200,"\"used_proxy\":null");
    /* Never fall back to direct when a proxy was selected or unknown. */
    check("{\"proxy\":\"http://127.0.0.1:9\"}",NULL,501,"not qualified");
    check("{}","http://127.0.0.1:9",501,"not qualified");
    check("{}",NULL,501,"not qualified");
    check("{\"proxy\":\"\",\"url\":\"http://huggingface.co/robots.txt\"}",NULL,501,"not qualified");
    return 0;
}
