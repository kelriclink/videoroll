#define _POSIX_C_SOURCE 200809L
#include "model_client_private.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "videoroll/json.h"
#include <curl/curl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unicode/utf8.h>

#define MAX_BODY (16U*1024U*1024U)
#define ERROR_BUDGET 16384U

typedef struct {char *data;size_t size,cap;} buffer;
struct vr_model_client {
    CURL *easy;
    CURLM *multi;
    struct curl_slist *headers;
    bool added;
    bool overflow,oom,declared_oversized;
    bool sse;
    long status;
    bool has_retry_after;
    double retry_after;
    uint64_t started;
    size_t max_bytes;
    char *request;
    size_t request_length;
    buffer raw;
    vr_model_result result;
};
static uint64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return 0;
    return (uint64_t)t.tv_sec*1000U+(uint64_t)t.tv_nsec/1000000U;
}
static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
static void clear_buffer(buffer *b){
    if(b->data)vr_crypto_clear(b->data,b->size);
    free(b->data);memset(b,0,sizeof(*b));
}
static bool append(buffer *b,const char *data,size_t n,size_t limit){
    if(n>limit-b->size)return false;
    size_t need=b->size+n+1U;
    if(need>b->cap){
        size_t cap=b->cap?b->cap:256U;
        while(cap<need)cap=cap>(limit+1U)/2U?limit+1U:cap*2U;
        char *p=realloc(b->data,cap);
        if(!p)return false;
        b->data=p;b->cap=cap;
    }
    if(n)memcpy(b->data+b->size,data,n);
    b->size+=n;b->data[b->size]=0;return true;
}
/* serde_json Value stores last duplicate key; yyjson preserves duplicates.
 * Select the last exact key, including length (not prefix before NUL). */
static yyjson_val *last(yyjson_val *obj,const char *key){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *k,*v,*out=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(obj,i,n,k,v){
        if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),key,len))out=v;
    }
    return out;
}
static bool eq(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool trim(const char **s,size_t *n){
    size_t start,length;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&length))return false;
    *s+=start;*n=length;return true;
}
static bool utf8(const char *s,size_t n){
    int32_t i=0;
    if(n>INT32_MAX)return false;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static yyjson_doc *canonical_doc(const char *raw,size_t n,size_t max,vr_error *e){
    vr_json_document *source=NULL;
    char *canonical=NULL;size_t length=0;
    yyjson_doc *out=NULL;
    if(vr_json_parse(raw,n,max,&source,e)&&vr_json_write_canonical(source,max,&canonical,&length,e))
        out=yyjson_read(canonical,length,0);
    if(canonical)vr_crypto_clear(canonical,length);
    free(canonical);vr_json_document_free(source);
    return out;
}
static bool append_content(buffer *b,yyjson_val *v,size_t limit){
    if(yyjson_is_str(v))return append(b,yyjson_get_str(v),yyjson_get_len(v),limit);
    if(yyjson_is_arr(v)){
        size_t i,n;yyjson_val *item;
        yyjson_arr_foreach(v,i,n,item){
            yyjson_val *text=yyjson_is_str(item)?item:last(item,"text");
            if(yyjson_is_str(text)&&!append(b,yyjson_get_str(text),yyjson_get_len(text),limit))return false;
        }
    }
    return true;
}
bool vr_model_decode_chat(const char *raw,size_t n,bool sse,size_t max,yyjson_doc **out,vr_error *e){
    *out=NULL;
    if(!raw||!max||max>MAX_BODY||n>max)return fail(e,VR_ERROR_INVALID_ARGUMENT,"response exceeds budget");
    if(!sse){
        *out=canonical_doc(raw,n,max,e);
        if(*out)return true;
        if(e->code==VR_ERROR_OUT_OF_MEMORY)return false;
        return fail(e,VR_ERROR_UNAVAILABLE,"response JSON invalid");
    }
    if(!utf8(raw,n))return fail(e,VR_ERROR_UNAVAILABLE,"response JSON invalid");
    bool done=false,ok=false;
    buffer content={0};
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *usage=doc?yyjson_mut_null(doc):NULL;
    if(!usage)goto oom;
    for(size_t at=0;at<n;){
        const char *line=raw+at;const char *newline=memchr(line,'\n',n-at);
        size_t length=newline?(size_t)(newline-line):n-at;
        at+=length+(newline?1U:0U);
        if(!trim(&line,&length))goto invalid;
        if(length<5U||memcmp(line,"data:",5U))continue;
        line+=5U;length-=5U;
        if(!trim(&line,&length))goto invalid;
        if(length==6U&&!memcmp(line,"[DONE]",6U)){done=true;break;}
        yyjson_doc *event=yyjson_read(line,length,0);
        if(!event)continue;
        yyjson_val *root=yyjson_doc_get_root(event);
        yyjson_val *error=last(root,"error");
        if(error&&!yyjson_is_null(error)){yyjson_doc_free(event);goto invalid;}
        yyjson_val *u=last(root,"usage");
        if(yyjson_is_obj(u)){usage=yyjson_val_mut_copy(doc,u);if(!usage){yyjson_doc_free(event);goto oom;}}
        yyjson_val *choice=yyjson_arr_get_first(last(root,"choices"));
        yyjson_val *finish=last(choice,"finish_reason");
        if(eq(finish,"stop"))done=true;
        else if(eq(finish,"length")||eq(finish,"content_filter")||eq(finish,"tool_calls")){yyjson_doc_free(event);goto invalid;}
        yyjson_val *delta=last(choice,"delta");
        if(!delta)delta=last(choice,"message");
        bool pushed=append_content(&content,last(delta,"content"),max);
        yyjson_doc_free(event);
        if(!pushed)goto oom;
    }
    const char *trimmed=content.data?content.data:"";size_t trimmed_n=content.size;
    if(!done||!trim(&trimmed,&trimmed_n)||!trimmed_n)goto invalid;
    yyjson_mut_val *root=yyjson_mut_obj(doc),*choices=yyjson_mut_arr(doc),*choice=yyjson_mut_obj(doc),*msg=yyjson_mut_obj(doc);
    yyjson_mut_val *text=yyjson_mut_strncpy(doc,content.data,content.size);
    if(!root||!choices||!choice||!msg||!text||
       !yyjson_mut_obj_add_val(doc,msg,"content",text)||
       !yyjson_mut_obj_add_val(doc,choice,"message",msg)||
       !yyjson_mut_arr_append(choices,choice)||
       !yyjson_mut_obj_add_val(doc,root,"choices",choices)||
       !yyjson_mut_obj_add_val(doc,root,"usage",usage))goto oom;
    yyjson_mut_doc_set_root(doc,root);
    size_t out_n=0;char *encoded=yyjson_mut_write(doc,0,&out_n);
    if(!encoded)goto oom;
    /* Output can be slightly larger than raw due to envelope construction.
     * Canonicalize nested token counters as serde Value would (last key wins). */
    size_t output_limit=max<=MAX_BODY-1024U?max+1024U:MAX_BODY;
    *out=canonical_doc(encoded,out_n,output_limit,e);
    vr_crypto_clear(encoded,out_n);free(encoded);
    if(!*out){if(e->code==VR_ERROR_OUT_OF_MEMORY)goto oom;goto invalid;}
    ok=true;goto done;
invalid:
    fail(e,VR_ERROR_UNAVAILABLE,"response JSON invalid");goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to decode model response");
done:
    clear_buffer(&content);yyjson_mut_doc_free(doc);return ok;
}
static bool contains_ci(yyjson_val *v,const char *needle){
    if(!yyjson_is_str(v))return false;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),k=strlen(needle);
    if(k>n)return false;
    for(size_t i=0;i<=n-k;i++)if(!strncasecmp(s+i,needle,k))return true;
    return false;
}
static bool equals_ci(yyjson_val *v,const char *needle){
    return yyjson_is_str(v)&&strlen(needle)==yyjson_get_len(v)&&!strncasecmp(yyjson_get_str(v),needle,strlen(needle));
}
vr_model_rejection vr_model_rejected_field(const char *raw,size_t n){
    if(!raw||n>ERROR_BUDGET)return VR_MODEL_REJECT_NONE;
    yyjson_doc *doc=yyjson_read(raw,n,0);
    if(!doc)return VR_MODEL_REJECT_NONE;
    yyjson_val *root=yyjson_doc_get_root(doc),*err=last(root,"error");
    if(!err)err=root;
    yyjson_val *code=last(err,"code"),*msg=last(err,"message");
    if(!yyjson_is_str(msg))msg=err;
    vr_model_rejection result=VR_MODEL_REJECT_NONE;
    if(equals_ci(code,"context_length_exceeded")||equals_ci(code,"context_window_exceeded")||
       contains_ci(msg,"maximum context length")||contains_ci(msg,"context length exceeded")||
       contains_ci(msg,"context window exceeded")||contains_ci(msg,"input tokens exceed"))result=VR_MODEL_REJECT_CONTEXT;
    else if(contains_ci(msg,"enable_thinking")&&
           (contains_ci(msg,"unsupported")||contains_ci(msg,"unknown")||contains_ci(msg,"not permitted")||
            contains_ci(msg,"not allowed")||contains_ci(msg,"extra forbidden")||contains_ci(msg,"unrecognized")))
        result=VR_MODEL_REJECT_THINKING;
    yyjson_doc_free(doc);return result;
}
static bool raw_ci(const char *s,size_t n,const char *needle){
    size_t k=strlen(needle);if(k>n)return false;
    for(size_t i=0;i<=n-k;i++)if(!strncasecmp(s+i,needle,k))return true;
    return false;
}
static size_t header(char *ptr,size_t size,size_t count,void *data){
    vr_model_client *c=data;
    if(size&&count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    if(n>=5U&&!memcmp(ptr,"HTTP/",5U)){
        const char *space=memchr(ptr,' ',n);
        if(space&&n-(size_t)(space-ptr)>=4U&&space[1]>='0'&&space[1]<='9'&&space[2]>='0'&&space[2]<='9'&&space[3]>='0'&&space[3]<='9'){
            c->status=(space[1]-'0')*100L+(space[2]-'0')*10L+(space[3]-'0');
            c->sse=false;c->has_retry_after=false;c->declared_oversized=false;
        }
    }else if(n>=15U&&!strncasecmp(ptr,"Content-Length:",15U)){
        const char *value=ptr+15U;size_t len=n-15U;
        if(trim(&value,&len)&&len){
            uint64_t length=0;bool valid=true;
            for(size_t i=0;i<len;i++){
                if(value[i]<'0'||value[i]>'9'||length>UINT64_MAX/10U||
                   (length==UINT64_MAX/10U&&(uint64_t)(value[i]-'0')>UINT64_MAX%10U)){valid=false;break;}
                length=length*10U+(uint64_t)(value[i]-'0');
            }
            if(valid&&c->status>=200&&c->status<300&&length>c->max_bytes)c->declared_oversized=true;
        }
    }else if(n>=13U&&!strncasecmp(ptr,"Content-Type:",13U)){
        c->sse=raw_ci(ptr+13U,n-13U,"text/event-stream");
    }else if(n>=12U&&!strncasecmp(ptr,"Retry-After:",12U)){
        const char *value=ptr+12U;size_t len=n-12U;
        if(trim(&value,&len)&&len&&len<64U){
            char copy[64];memcpy(copy,value,len);copy[len]=0;
            bool decimal=true;
            for(size_t i=0;i<len;i++)if((copy[i]<'0'||copy[i]>'9')&&copy[i]!='.'&&copy[i]!='+'&&copy[i]!='-'&&copy[i]!='e'&&copy[i]!='E'){decimal=false;break;}
            char *end=NULL;double v=decimal?strtod(copy,&end):0;
            if(decimal&&end==copy+len&&isfinite(v)&&v>=0){c->has_retry_after=true;c->retry_after=v;}
        }
    }
    /* After complete headers, reject large responses and non-400 error
     * statuses before reading an unbounded or stalled error body. */
    if((n==2U&&ptr[0]=='\r'&&ptr[1]=='\n')||(n==1U&&ptr[0]=='\n')){
        if(c->declared_oversized||(c->status>=300&&c->status!=400))return 0;
    }
    return n;
}
static size_t write_body(char *ptr,size_t size,size_t count,void *data){
    vr_model_client *c=data;
    if(size&&count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    size_t limit=c->status>=200&&c->status<300?c->max_bytes:ERROR_BUDGET;
    if(n>limit-c->raw.size){c->overflow=true;return 0;}
    if(!append(&c->raw,ptr,n,limit)){c->oom=true;return 0;}
    return n;
}
static bool loopback_endpoint(const char *s){
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL,*user=NULL,*pass=NULL;
    bool okay=u&&curl_url_set(u,CURLUPART_URL,s,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK&&!strcmp(scheme,"http")&&
        curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&!strcmp(host,"127.0.0.1")&&
        curl_url_get(u,CURLUPART_USER,&user,0)==CURLUE_NO_USER&&curl_url_get(u,CURLUPART_PASSWORD,&pass,0)==CURLUE_NO_PASSWORD;
    /* Require numeric literal in original input; URL normalization cannot make
     * a different host eligible. */
    okay=okay&&!strncmp(s,"http://127.0.0.1:",17U);
    curl_free(scheme);curl_free(host);curl_free(user);curl_free(pass);if(u)curl_url_cleanup(u);return okay;
}
static bool configured_endpoint(const char *s){
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL;
    bool ok=u&&curl_url_set(u,CURLUPART_URL,s,CURLU_DISALLOW_USER)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&
        (!strcmp(scheme,"https")||(!strcmp(scheme,"http")&&
         (!strcmp(host,"127.0.0.1")||!strcasecmp(host,"localhost"))));
    curl_free(scheme);curl_free(host);if(u)curl_url_cleanup(u);return ok;
}
static void release_transfer(vr_model_client *c){
    if(c->added){curl_multi_remove_handle(c->multi,c->easy);c->added=false;}
    if(c->easy){curl_easy_cleanup(c->easy);c->easy=NULL;}
    if(c->multi){curl_multi_cleanup(c->multi);c->multi=NULL;}
    for(struct curl_slist *p=c->headers;p;p=p->next)if(p->data)vr_crypto_clear(p->data,strlen(p->data));
    curl_slist_free_all(c->headers);c->headers=NULL;
    if(c->request)vr_crypto_clear(c->request,c->request_length);
    free(c->request);c->request=NULL;c->request_length=0;
    clear_buffer(&c->raw);
}
static bool add_header(vr_model_client *c,const char *line){
    struct curl_slist *p=curl_slist_append(c->headers,line);
    if(!p)return false;
    c->headers=p;return true;
}
static bool start(const char *url,const char *token,size_t token_length,const char *body,
                                       size_t body_length,size_t max,uint64_t timeout,bool accept_sse,bool configured,
                                       vr_model_client **out,vr_error *e){
    *out=NULL;
    if(!url||!body||!body_length||body_length>MAX_BODY||!max||max>MAX_BODY||!timeout||timeout>1200000U||
       token_length>16384U||(token_length&&(!token||memchr(token,0,token_length)||memchr(token,'\r',token_length)||memchr(token,'\n',token_length))))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid model request");
    if(!vr_curl_runtime_init(e))return false;
    if(configured?!configured_endpoint(url):!loopback_endpoint(url))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,configured?"configured model endpoint requires HTTPS or loopback":
            "isolated model transport requires numeric loopback");
    vr_model_client *c=calloc(1,sizeof(*c));
    if(!c)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate model request");
    c->max_bytes=max;c->started=now_ms();c->request_length=body_length;
    c->easy=curl_easy_init();c->multi=curl_multi_init();c->request=malloc(body_length);
    if(!c->easy||!c->multi||!c->request||!add_header(c,"Content-Type: application/json")||
       !add_header(c,"Expect:")||(accept_sse&&!add_header(c,"Accept: text/event-stream")))goto setup_error;
    memcpy(c->request,body,body_length);
    if(token_length){
        static const char prefix[]="Authorization: Bearer ";
        char *auth=malloc(sizeof(prefix)+token_length);
        if(!auth)goto setup_error;
        memcpy(auth,prefix,sizeof(prefix)-1U);memcpy(auth+sizeof(prefix)-1U,token,token_length);
        auth[sizeof(prefix)-1U+token_length]=0;
        bool ok=add_header(c,auth);vr_crypto_clear(auth,sizeof(prefix)+token_length);free(auth);
        if(!ok)goto setup_error;
    }
#define SET(option,value) do{if(curl_easy_setopt(c->easy,option,value)!=CURLE_OK)goto setup_error;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_PROTOCOLS_STR,configured?"https,http":"http");
    SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);
    SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_PROXY,"");SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_POST,1L);SET(CURLOPT_POSTFIELDS,c->request);SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)body_length);
    SET(CURLOPT_HTTPHEADER,c->headers);SET(CURLOPT_WRITEFUNCTION,write_body);SET(CURLOPT_WRITEDATA,c);
    SET(CURLOPT_HEADERFUNCTION,header);SET(CURLOPT_HEADERDATA,c);
    SET(CURLOPT_TIMEOUT_MS,(long)timeout);SET(CURLOPT_CONNECTTIMEOUT_MS,(long)timeout);
#undef SET
    if(curl_multi_add_handle(c->multi,c->easy)!=CURLM_OK)goto setup_error;
    c->added=true;*out=c;return true;
setup_error:
    vr_model_client_free(c);return fail(e,VR_ERROR_UNAVAILABLE,"model transport setup failed");
}
bool vr_model_client_start_with_accept(const char *url,const char *token,size_t token_length,const char *body,
    size_t length,size_t max,uint64_t timeout,bool accept_sse,vr_model_client **out,vr_error *e){
    return start(url,token,token_length,body,length,max,timeout,accept_sse,false,out,e);
}
bool vr_model_client_start_configured(const vr_model_provider *p,const char *body,
    size_t length,size_t max,uint64_t timeout,vr_model_client **out,vr_error *e){
    return start(p->endpoint,p->api_key,p->api_key_length,body,length,max,timeout,false,true,out,e);
}
bool vr_model_client_start(const char *url,const char *token,size_t token_length,const char *body,
                           size_t body_length,size_t max,uint64_t timeout,vr_model_client **out,vr_error *e){
    return vr_model_client_start_with_accept(url,token,token_length,body,body_length,max,timeout,false,out,e);
}
static void finish(vr_model_client *c,CURLcode code,vr_error *e){
    long status=0;curl_off_t declared=-1;
    (void)curl_easy_getinfo(c->easy,CURLINFO_RESPONSE_CODE,&status);
    (void)curl_easy_getinfo(c->easy,CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,&declared);
    c->result.status=status;c->result.elapsed_ms=now_ms()-c->started;
    if(status&&(status<200||status>=300)){
        c->result.outcome=VR_MODEL_HTTP_ERROR;c->result.has_retry_after=c->has_retry_after;
        c->result.retry_after=c->retry_after;
        if(status==400&&code==CURLE_OK&&!c->overflow)c->result.rejection=vr_model_rejected_field(c->raw.data,c->raw.size);
    }else if(c->overflow||c->declared_oversized||(declared>=0&&(uint64_t)declared>c->max_bytes)){
        c->result.outcome=VR_MODEL_OVERSIZED;c->result.oversized_declared=c->declared_oversized||(declared>=0&&(uint64_t)declared>c->max_bytes);
    }else if(c->oom)c->result.outcome=VR_MODEL_LOCAL_ERROR;
    else if(code!=CURLE_OK)c->result.outcome=status?VR_MODEL_READ_ERROR:VR_MODEL_TRANSPORT_ERROR;
    else if(vr_model_decode_chat(c->raw.data?c->raw.data:"",c->raw.size,c->sse,c->max_bytes,&c->result.envelope,e))
        c->result.outcome=VR_MODEL_SUCCESS;
    else c->result.outcome=e->code==VR_ERROR_OUT_OF_MEMORY?VR_MODEL_LOCAL_ERROR:VR_MODEL_INVALID_JSON;
    release_transfer(c);
}
bool vr_model_client_poll(vr_model_client *c,unsigned wait_ms,vr_error *e){
    if(!c)return fail(e,VR_ERROR_INVALID_ARGUMENT,"missing model request");
    if(c->result.outcome!=VR_MODEL_PENDING)return true;
    int running=0;
    if(curl_multi_perform(c->multi,&running)!=CURLM_OK)goto failed;
    if(running&&wait_ms){
        if(wait_ms>100U)wait_ms=100U;
        if(curl_multi_poll(c->multi,NULL,0,(int)wait_ms,NULL)!=CURLM_OK||
           curl_multi_perform(c->multi,&running)!=CURLM_OK)goto failed;
    }
    int messages=0;CURLMsg *msg;
    while((msg=curl_multi_info_read(c->multi,&messages)))if(msg->msg==CURLMSG_DONE){finish(c,msg->data.result,e);return true;}
    return true;
failed:
    c->result.outcome=VR_MODEL_LOCAL_ERROR;c->result.elapsed_ms=now_ms()-c->started;
    release_transfer(c);return fail(e,VR_ERROR_UNAVAILABLE,"model transport poll failed");
}
void vr_model_client_cancel(vr_model_client *c){
    if(c&&c->result.outcome==VR_MODEL_PENDING){
        c->result.outcome=VR_MODEL_CANCELED;c->result.elapsed_ms=now_ms()-c->started;release_transfer(c);
    }
}
const vr_model_result *vr_model_client_result(const vr_model_client *c){return c?&c->result:NULL;}
void vr_model_client_take_result(vr_model_client *c,vr_model_result *result){
    *result=c->result;c->result.envelope=NULL;
}
void vr_model_client_free(vr_model_client *c){
    if(!c)return;
    release_transfer(c);yyjson_doc_free(c->result.envelope);free(c);
}
