#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_provider.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include <curl/curl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool fail(vr_error *e, vr_error_code code, const char *message) {
    vr_error_set(e,code,"%s",message);return false;
}
static const char *value_string(yyjson_val *object,const char *key,const char *fallback) {
    yyjson_val *v=yyjson_obj_get(object,key);
    const char *s=yyjson_get_str(v);
    return s?s:fallback;
}
static bool c_string(yyjson_val *object,const char *key) {
    yyjson_val *v=yyjson_obj_get(object,key);
    return !yyjson_is_str(v)||strlen(yyjson_get_str(v))==yyjson_get_len(v);
}
static char *trimmed(const char *s) {
    size_t at,n;
    if(!vr_management_trim_unicode_space(s,strlen(s),&at,&n))return NULL;
    return strndup(s+at,n);
}
bool vr_model_provider_select(yyjson_val *profile,const char *provider_id,const char *model_id,
                              char **provider,char **model,vr_error *e) {
    *provider=NULL;*model=NULL;
    if(!c_string(profile,"translate_model_provider_id")||!c_string(profile,"translate_model_id"))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid selected translation model");
    char *gp=trimmed(value_string(profile,"translate_model_provider_id",""));
    char *gm=trimmed(value_string(profile,"translate_model_id",""));
    char *p=trimmed(provider_id?provider_id:""), *m=trimmed(model_id?model_id:"");
    bool ok=false;
    if(!gp||!gm||!p||!m){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation selection");goto done;}
    bool inherited=!p[0]||strcmp(p,"legacy")==0;
    const char *selected=inherited?gp:p;
    const char *selected_model=inherited||(!m[0]&&strcmp(selected,gp)==0)?gm:m;
    if(!selected[0]||strcmp(selected,"legacy")==0||!selected_model[0]){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"select a model in the global model service settings");goto done;
    }
    *provider=strdup(selected);*model=strdup(selected_model);
    ok=*provider&&*model;
    if(!ok){free(*provider);free(*model);*provider=NULL;*model=NULL;fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation selection");}
done:
    free(gp);free(gm);free(p);free(m);return ok;
}
static yyjson_val *find_id(yyjson_val *array,const char *id) {
    if(!yyjson_is_arr(array))return NULL;
    size_t i,n;yyjson_val *v;
    yyjson_arr_foreach(array,i,n,v){
        yyjson_val *key=yyjson_obj_get(v,"id");
        const char *s=yyjson_get_str(key);
        if(s&&yyjson_get_len(key)==strlen(id)&&memcmp(s,id,strlen(id))==0)return v;
    }
    return NULL;
}
uint64_t vr_model_provider_positive_token(yyjson_val *v) {
    uint64_t n=0;
    if(yyjson_is_uint(v))n=yyjson_get_uint(v);
    else if(yyjson_is_str(v)){
        const char *s=yyjson_get_str(v);size_t len=yyjson_get_len(v),at=0U;
        if(len&&s[0]=='+')at++;
        if(at==len)return 0;
        for(;at<len;at++){
            if(s[at]<'0'||s[at]>'9'||n>9007199254740991ULL/10U)return 0;
            n=n*10U+(uint64_t)(s[at]-'0');
        }
    }
    return n>9007199254740991ULL?0:n;
}
static uint64_t clamped_uint(yyjson_val *v,uint64_t fallback,uint64_t low,uint64_t high){
    uint64_t n=yyjson_is_uint(v)?yyjson_get_uint(v):fallback;
    return n<low?low:n>high?high:n;
}
static bool boolean(yyjson_val *obj,const char *key,bool fallback){
    yyjson_val *v=yyjson_obj_get(obj,key);return yyjson_is_bool(v)?yyjson_get_bool(v):fallback;
}
static char *endpoint(const char *raw,vr_error *e) {
    CURLU *url=curl_url();
    char *scheme=NULL,*host=NULL,*user=NULL,*password=NULL,*path=NULL,*result=NULL,*copy=NULL,*adjusted=NULL;
    if(!url){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to parse translation URL");return NULL;}
    if(curl_url_set(url,CURLUPART_URL,raw,CURLU_NON_SUPPORT_SCHEME)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_SCHEME,&scheme,0U)!=CURLUE_OK){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;
    }
    if(strcasecmp(scheme,"https")&&strcasecmp(scheme,"http")){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL requires HTTPS or loopback");goto done;
    }
    if(curl_url_get(url,CURLUPART_HOST,&host,0U)!=CURLUE_OK){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;
    }
    (void)curl_url_get(url,CURLUPART_USER,&user,0U);
    (void)curl_url_get(url,CURLUPART_PASSWORD,&password,0U);
    /* Rust Url::host_str returns bracketed IPv6; its exact allowlist
     * includes ::1 but not [::1], so do not broaden the HTTP boundary. */
    bool loopback=!strcmp(host,"127.0.0.1")||!strcasecmp(host,"localhost");
    if((strcasecmp(scheme,"https")&&(strcasecmp(scheme,"http")||!loopback))||(user&&*user)||password){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL requires HTTPS or loopback");goto done;
    }
    if(curl_url_get(url,CURLUPART_PATH,&path,0U)!=CURLUE_OK){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;
    }
    static const char suffix[]="/chat/completions";
    size_t n=strlen(path),sn=sizeof(suffix)-1U;
    if(n<sn||memcmp(path+n-sn,suffix,sn)){
        while(n&&path[n-1U]=='/')n--;
        if(n>SIZE_MAX-sn-1U){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to parse translation URL");goto done;}
        adjusted=malloc((n?n:3U)+sn+1U);
        if(!adjusted){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to parse translation URL");goto done;}
        if(n)memcpy(adjusted,path,n);else{memcpy(adjusted,"/v1",3U);n=3U;}
        memcpy(adjusted+n,suffix,sn+1U);
        if(curl_url_set(url,CURLUPART_PATH,adjusted,0U)!=CURLUE_OK){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;
        }
    }
    if(curl_url_get(url,CURLUPART_URL,&result,CURLU_NO_DEFAULT_PORT)!=CURLUE_OK){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;
    }
    copy=strdup(result);
    if(!copy)fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation URL");
done:
    curl_free(scheme);curl_free(host);curl_free(user);curl_free(password);curl_free(path);curl_free(result);
    free(adjusted);curl_url_cleanup(url);return copy;
}
void vr_model_provider_clear(vr_model_provider *p){
    if(!p)return;
    free(p->id);free(p->endpoint);free(p->model);free(p->api_type);free(p->reasoning_effort);
    vr_secret_compat_free(p->api_key,p->api_key_length);
    memset(p,0,sizeof(*p));
}
bool vr_model_provider_resolve(yyjson_val *profile,yyjson_val *catalog,const char *provider_id,
                               const char *model_id,vr_model_provider *out,vr_error *e){
    memset(out,0,sizeof(*out));
    bool ok=false;
    if(!vr_model_provider_select(profile,provider_id,model_id,&out->id,&out->model,e))goto done;
    if(!strcmp(out->id,"index_translate")){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"Index-Translate must use its own API adapter, not an OpenAI provider");goto done;
    }
    yyjson_val *providers=yyjson_obj_get(catalog,"providers");
    if(yyjson_is_arr(providers)&&yyjson_arr_size(providers)>200U){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"provider catalog exceeds configured limit");goto done;
    }
    yyjson_val *entry=find_id(providers,out->id);
    if(!entry){fail(e,VR_ERROR_NOT_FOUND,"selected translation provider was removed");goto done;}
    yyjson_val *model=find_id(yyjson_obj_get(entry,"models"),out->model);
    if(!model){fail(e,VR_ERROR_NOT_FOUND,"selected translation model was removed");goto done;}
    const char *raw=value_string(entry,"base_url",NULL);
    if(!raw){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation provider base_url absent");goto done;}
    const char *api=value_string(entry,"api_type","openai");
    if(!c_string(entry,"api_type")||(strcmp(api,"openai")&&strcmp(api,"cerebras"))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"unsupported translation provider API type");goto done;
    }
    out->context_window=vr_model_provider_positive_token(yyjson_obj_get(model,"context_window"));
    out->max_output_tokens=vr_model_provider_positive_token(yyjson_obj_get(model,"max_output_tokens"));
    if(out->context_window&&out->max_output_tokens>=out->context_window){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"model maximum output must fit into context");goto done;
    }
    yyjson_val *encoded=yyjson_obj_get(entry,"api_key_enc");
    const char *key=yyjson_get_str(encoded);
    if(!vr_secret_compat_decode(key?key:"",key?yyjson_get_len(encoded):0U,&out->api_key,&out->api_key_length,e))goto done;
    /* A NUL credential cannot safely form a C HTTP header; fail closed. */
    if(out->api_key_length>16384U||(out->api_key&&(memchr(out->api_key,'\r',out->api_key_length)||
       memchr(out->api_key,'\n',out->api_key_length)||memchr(out->api_key,0,out->api_key_length)))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored translation token");goto done;
    }
    if(!c_string(entry,"base_url")){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation base URL invalid");goto done;}
    out->endpoint=endpoint(raw,e);
    if(!out->endpoint)goto done;
    if(!c_string(model,"openai_reasoning_effort")){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored reasoning effort");goto done;
    }
    out->api_type=strdup(api);
    out->reasoning_effort=strdup(value_string(model,"openai_reasoning_effort","default"));
    if(!out->api_type||!out->reasoning_effort){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation settings");goto done;}
    yyjson_val *temperature=yyjson_obj_get(model,"temperature");
    double t=yyjson_is_num(temperature)?yyjson_get_num(temperature):0.2;
    out->temperature=t<0.0?0.0:t>2.0?2.0:t;
    out->enable_thinking=boolean(model,"enable_thinking",false);
    out->fast_mode=boolean(model,"fast_mode",false);
    out->agent_stream=boolean(model,"agent_stream",true);
    out->timeout_seconds=clamped_uint(yyjson_obj_get(entry,"timeout_seconds"),180U,5U,1200U);
    out->max_retries=(unsigned)clamped_uint(yyjson_obj_get(entry,"max_retries"),3U,1U,10U);
    ok=true;
done:
    if(!ok)vr_model_provider_clear(out);
    return ok;
}
static bool put_string(yyjson_mut_doc *doc,yyjson_mut_val *body,const char *name,const char *value){
    yyjson_mut_val *key=yyjson_mut_strcpy(doc,name),*v=yyjson_mut_strcpy(doc,value);
    return key&&v&&yyjson_mut_obj_put(body,key,v);
}
bool vr_model_provider_apply_openai_options(const vr_model_provider *provider,yyjson_mut_doc *doc,
                                             yyjson_mut_val *body,vr_error *e){
    if(!yyjson_mut_is_obj(body))return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation request must be object");
    if(strcmp(provider->api_type,"openai"))return true;
    if(provider->fast_mode&&!put_string(doc,body,"service_tier","priority"))goto oom;
    if(strcmp(provider->reasoning_effort,"default")){
        if(!put_string(doc,body,"reasoning_effort",provider->reasoning_effort))goto oom;
        (void)yyjson_mut_obj_remove_key(body,"temperature");
        (void)yyjson_mut_obj_remove_key(body,"enable_thinking");
        (void)yyjson_mut_obj_remove_key(body,"chat_template_kwargs");
        yyjson_mut_val *limit=yyjson_mut_obj_remove_key(body,"max_tokens");
        if(limit){
            yyjson_mut_val *key=yyjson_mut_strcpy(doc,"max_completion_tokens");
            if(!key||!yyjson_mut_obj_put(body,key,limit))goto oom;
        }
    }
    return true;
oom:
    return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation request options");
}
