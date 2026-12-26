#define _GNU_SOURCE
#include "videoroll/subtitle_diagnostic_transport.h"
#include <string.h>

/* GNU ld --wrap, never compiled into either deployed executable. */
bool __wrap_vr_subtitle_diagnostic_asr_post(const char *url,const char *token,size_t token_n,
    const char *payload,size_t n,bool multipart,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *error) {
    (void)error;
    if (atomic_load(cancel) || token_n!=7 || memcmp(token,"fixture",7)) return false;
    const char *data="{\"text\":\"sample\"}";
    if (!multipart) {
        if (!strstr(url,"api.cloudflare.com/client/v4/accounts/example/ai/run/@cf/test") ||
            !memmem(payload,n,"UklG",4)) return false;
        data="{\"success\":true,\"result\":{\"text\":\"sample\"}}";
    } else if (strstr(url,"api.groq.com/openai/v1/audio/transcriptions")) {
        if (!memmem(payload,n,"fLaC",4)) return false;
    } else {
        if (strcmp(url,"https://example.org/v1/audio/transcriptions") || !memmem(payload,n,"RIFF",4)) return false;
        if (memmem(payload,n,"temperature",11)) {
            out->model.outcome=VR_MODEL_HTTP_ERROR;
            out->model.status=422;
            return true;
        }
        if (memmem(payload,n,"beam_size",9)) return false;
        data="{\"text\":\"retry\"}";
    }
    out->model.outcome=VR_MODEL_SUCCESS;
    out->raw=strdup(data);
    out->raw_length=out->raw_capacity=strlen(data);
    out->raw_complete=true;
    return out->raw!=NULL;
}

bool __wrap_vr_subtitle_diagnostic_https_post(const char *url,const char *token,size_t token_n,
    const char *payload,size_t n,const char *agent,uint64_t timeout,size_t max_bytes,
    bool chat,const atomic_bool *cancel,vr_subtitle_diagnostic_result *out,vr_error *error) {
    (void)error;
    if (chat) {
        bool index_mode=agent && !strcmp(agent,"Index-Translate-Client/1.0");
        if (token_n || timeout<5000 || timeout>300000 || max_bytes!=262144 ||
            strcmp(url,index_mode?"https://index-translate.bilibili.com/v1/chat/completions":
                                  "https://example.org/v1/chat/completions")) return false;
        const char *marker=index_mode?"enable_thinking":"json_object";
        if (!memmem(payload,n,marker,strlen(marker))) return false;
        out->attempted=true;
        out->model.status=200;
        out->model.outcome=VR_MODEL_SUCCESS;
        const char *data=index_mode?
            "{\"choices\":[{\"message\":{\"content\":\" index result \"}}]}":
            "{\"choices\":[{\"message\":{\"content\":\"{\\\"translation\\\":\\\"result\\\"}\"}}],"
            "\"usage\":{\"prompt_tokens\":7,\"completion_tokens\":3,\"total_tokens\":10}}";
        if (memmem(payload,n,"empty-test",10)) data="{\"choices\":[]}";
        if (memmem(payload,n,"fallback-test",13)) data="{\"choices\":[{\"message\":{\"content\":\"{}\"}}]}";
        out->model.envelope=yyjson_read(data,strlen(data),0);
        return out->model.envelope!=NULL;
    }
    if (agent || chat || !timeout || !max_bytes || atomic_load(cancel) ||
        strcmp(url,"https://api.openai.com/v1/embeddings") || token_n!=7 ||
        memcmp(token,"fixture",7) || !memmem(payload,n,"sample",6)) return false;
    const char *data="{\"data\":[{\"embedding\":[0.125,0.25]}]}";
    out->model.outcome=VR_MODEL_SUCCESS;
    out->model.envelope=yyjson_read(data,strlen(data),0);
    return out->model.envelope!=NULL;
}
