#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_translation.h"
#include "videoroll/crypto.h"
#include "videoroll/secret_compat.h"
#include "videoroll/json.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TRANSLATION_PAYLOAD_MAX (16U*1024U*1024U)
struct vr_model_translation {
    vr_model_client *client;
    yyjson_mut_doc *doc;
    char *endpoint,*token;
    size_t token_length,max_response;
    uint64_t timeout_ms;
    bool accept_sse,cerebras,terminal,fallback;
    unsigned attempts;
    vr_model_attempt_observer observer;
    void *opaque;
    vr_model_result local;
};
static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
static bool put_bool(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,bool value){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key),*v=yyjson_mut_bool(d,value);
    return k&&v&&yyjson_mut_obj_put(o,k,v);
}
static bool put_string(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,const char *value){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key),*v=yyjson_mut_strcpy(d,value);
    return k&&v&&yyjson_mut_obj_put(o,k,v);
}
static void clear_secret(vr_model_translation *t){
    vr_secret_compat_free(t->token,t->token_length);t->token=NULL;t->token_length=0;
}
static bool launch(vr_model_translation *t,vr_error *e){
    size_t n=0;char *body=yyjson_mut_write(t->doc,0,&n);
    if(!body)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to encode translation request");
    bool ok=vr_model_client_start_with_accept(t->endpoint,t->token,t->token_length,body,n,t->max_response,t->timeout_ms,t->accept_sse,&t->client,e);
    vr_crypto_clear(body,n);free(body);
    if(ok)t->attempts++;
    return ok;
}
bool vr_model_translation_start(const vr_model_provider *p,const char *payload,size_t n,size_t max,
                                vr_model_attempt_observer cb,void *opaque,
                                vr_model_translation **out,vr_error *e){
    *out=NULL;
    if(!p||!p->endpoint||!p->api_type||!p->reasoning_effort||!payload||!n||n>TRANSLATION_PAYLOAD_MAX||
       p->timeout_seconds<5U||p->timeout_seconds>1200U||p->api_key_length>16384U||
       (p->api_key_length&&!p->api_key)||
       (strcmp(p->api_type,"openai")&&strcmp(p->api_type,"cerebras")))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation operation");
    vr_model_translation *t=calloc(1,sizeof(*t));
    if(!t)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation operation");
    bool ok=false;
    vr_json_document *source=NULL;char *canonical=NULL;size_t canonical_n=0;
    yyjson_doc *parsed=NULL;
    if(!vr_json_parse(payload,n,TRANSLATION_PAYLOAD_MAX,&source,e)||
       !vr_json_write_canonical(source,TRANSLATION_PAYLOAD_MAX,&canonical,&canonical_n,e))goto done;
    parsed=yyjson_read(canonical,canonical_n,0);
    if(!parsed||!yyjson_is_obj(yyjson_doc_get_root(parsed))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation request must be an object");goto done;
    }
    t->doc=yyjson_doc_mut_copy(parsed,NULL);
    t->endpoint=strdup(p->endpoint);
    if(p->api_key_length){
        t->token=malloc(p->api_key_length+1U);
        if(t->token){memcpy(t->token,p->api_key,p->api_key_length);t->token[p->api_key_length]=0;t->token_length=p->api_key_length;}
    }
    if(!t->doc||!t->endpoint||(p->api_key_length&&!t->token)){
        fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation request");goto done;
    }
    t->max_response=max;t->timeout_ms=p->timeout_seconds*1000U;t->accept_sse=p->enable_thinking;
    t->cerebras=!strcmp(p->api_type,"cerebras");t->observer=cb;t->opaque=opaque;
    yyjson_mut_val *body=yyjson_mut_doc_get_root(t->doc);
    if(p->enable_thinking){
        if(!put_bool(t->doc,body,"stream",true))goto mutate_error;
        if(t->cerebras){
            (void)yyjson_mut_obj_remove_key(body,"response_format");
            (void)yyjson_mut_obj_remove_key(body,"chat_template_kwargs");
            yyjson_mut_val *limit=yyjson_mut_obj_remove_key(body,"max_tokens");
            if(limit){
                yyjson_mut_val *key=yyjson_mut_strcpy(t->doc,"max_completion_tokens");
                if(!key||!yyjson_mut_obj_put(body,key,limit))goto mutate_error;
            }
            if(!put_string(t->doc,body,"reasoning_format","parsed"))goto mutate_error;
        }else if(!put_bool(t->doc,body,"enable_thinking",true))goto mutate_error;
    }
    if(!vr_model_provider_apply_openai_options(p,t->doc,body,e))goto done;
    if(!launch(t,e))goto done;
    *out=t;ok=true;goto done;
mutate_error:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to prepare translation request");
done:
    if(canonical)vr_crypto_clear(canonical,canonical_n);
    free(canonical);yyjson_doc_free(parsed);vr_json_document_free(source);
    if(!ok)vr_model_translation_free(t);
    return ok;
}
static bool recordable(vr_model_outcome o){
    return o==VR_MODEL_SUCCESS||o==VR_MODEL_TRANSPORT_ERROR||o==VR_MODEL_HTTP_ERROR||
        o==VR_MODEL_OVERSIZED||o==VR_MODEL_READ_ERROR||o==VR_MODEL_INVALID_JSON;
}
bool vr_model_translation_poll(vr_model_translation *t,unsigned wait_ms,vr_error *e){
    if(!t)return fail(e,VR_ERROR_INVALID_ARGUMENT,"missing translation operation");
    if(t->terminal)return true;
    if(t->fallback){
        t->fallback=false;
        if(!launch(t,e)){
            t->local.outcome=VR_MODEL_LOCAL_ERROR;t->terminal=true;clear_secret(t);return false;
        }
    }
    bool polled=vr_model_client_poll(t->client,wait_ms,e);
    const vr_model_result *result=vr_model_client_result(t->client);
    if(result->outcome==VR_MODEL_PENDING)return polled;
    /* Only this transition emits an attempt, then consumes it or becomes
     * terminal. Re-polling a terminal state cannot double-record. */
    if(recordable(result->outcome)&&t->observer)t->observer(t->opaque,result);
    if(t->attempts==1U&&t->accept_sse&&!t->cerebras&&result->outcome==VR_MODEL_HTTP_ERROR&&
       result->status==400&&result->rejection==VR_MODEL_REJECT_THINKING){
        yyjson_mut_val *body=yyjson_mut_doc_get_root(t->doc);
        (void)yyjson_mut_obj_remove_key(body,"enable_thinking");
        (void)yyjson_mut_obj_remove_key(body,"chat_template_kwargs");
        vr_model_client_free(t->client);t->client=NULL;t->fallback=true;
        /* Caller may cancel/verify lease before next network attempt. */
        return true;
    }
    t->terminal=true;clear_secret(t);return polled;
}
const vr_model_result *vr_model_translation_result(const vr_model_translation *t){
    if(!t)return NULL;
    if(!t->terminal)return &t->local;
    return t->client?vr_model_client_result(t->client):&t->local;
}
bool vr_model_translation_fallback_pending(const vr_model_translation *t){return t&&t->fallback&&!t->terminal;}
unsigned vr_model_translation_attempts(const vr_model_translation *t){return t?t->attempts:0;}
void vr_model_translation_cancel(vr_model_translation *t){
    if(!t||t->terminal)return;
    if(t->client)vr_model_client_cancel(t->client);
    t->fallback=false;t->terminal=true;t->local.outcome=VR_MODEL_CANCELED;clear_secret(t);
}
void vr_model_translation_free(vr_model_translation *t){
    if(!t)return;
    vr_model_client_free(t->client);yyjson_mut_doc_free(t->doc);clear_secret(t);free(t->endpoint);free(t);
}
bool vr_model_translation_retry_delay(unsigned configured,unsigned attempt,const vr_model_result *r,
                                      bool malformed_single,uint64_t *delay_ms){
    if(!r||!delay_ms)return false;
    unsigned attempts=configured<1U?1U:configured>11U?11U:configured;
    if(attempt>=attempts-1U)return false;
    if(r->outcome==VR_MODEL_SUCCESS&&malformed_single){*delay_ms=2000U;return true;}
    bool retry=r->outcome==VR_MODEL_TRANSPORT_ERROR||r->outcome==VR_MODEL_READ_ERROR||
        (r->outcome==VR_MODEL_HTTP_ERROR&&(r->status==429||r->status==500||r->status==502||r->status==503||r->status==504));
    if(retry){
        *delay_ms=1000U*(1U<<(attempt>3U?3U:attempt));
        if(r->has_retry_after&&isfinite(r->retry_after)&&r->retry_after>0){
            uint64_t upstream=(uint64_t)ceil(fmin(86400.0,r->retry_after)*1000.0);
            if(upstream>*delay_ms)*delay_ms=upstream;
        }
    }
    return retry;
}
