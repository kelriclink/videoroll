/* No provider requests. Each case stops before the network transfer. */
#include "videoroll/subtitle_model_proxy_execution.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static void check(const char *body,const char *saved,const char *contains){
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);
    char *reply=NULL;bool plain=false;
    assert(vr_subtitle_model_proxy_execute_snapshot(body,strlen(body),saved,&cancelled,&reply,&plain)==200);
    assert(reply&&!plain&&strstr(reply,contains));
    assert(!strstr(reply,"secret"));
    free(reply);
}

int main(void){
    check("{\"url\":\"https://example.invalid/\"}",NULL,"model proxy test URL must be an HTTP(S) huggingface.co URL");
    check("{\"url\":\"https://example.invalid/\",\"proxy\":\"\"}",NULL,"\"used_proxy\":null");
    check("{\"url\":\"https://example.invalid/\",\"proxy\":\"http://user:secret@proxy.example\"}",NULL,"[redacted proxy]");
    check("{\"proxy\":\"file:///secret\"}",NULL,"invalid model download proxy");
    check("{}","file:///secret","invalid model download proxy");
    check("{}",NULL,"model download proxy settings are unavailable");
    check("{\"url\":\"http://huggingface.co:9999/robots.txt\"}",NULL,"on its default port");
    return 0;
}
