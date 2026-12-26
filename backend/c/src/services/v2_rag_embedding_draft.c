#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_rag_embedding_draft.h"
#include "videoroll/subtitle_diagnostic_transport.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <curl/curl.h>
#include <float.h>
#include <fenv.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#define REQUEST_CAP (2U*1024U*1024U)
#define ENDPOINT_CAP 2048U
#define MODEL_CAP 4096U
#define VECTOR_MAX 4096U
_Static_assert(FLT_RADIX==2&&FLT_MANT_DIG==24&&FLT_MAX_EXP==128,"RAG vector requires binary32");
struct vr_v2_rag_embedding_owner {
    const vr_config *config;
    const char *frame;size_t frame_length;
    const atomic_bool *cancel;
    vr_rag_embedding_wire_owner *wire;
    atomic_bool consumed;
    /* One exact transport outcome retained, never body/key/model/text. */
    bool attempted,raw_complete;
    long receipt_status;
    size_t receipt_length;
    vr_model_outcome receipt_outcome;
};
/* No protected ingress or immutable config lifetime minted this owner.
 * Even the experimental diagnostic compile flag grants no authority. */
static bool authority(const vr_v2_rag_embedding_owner *o){(void)o;return false;}
static bool current(const vr_v2_rag_embedding_owner *o,const vr_config *cfg,const atomic_bool *cancel){
    return authority(o)&&o&&cfg&&o->config==cfg&&cancel&&o->cancel==cancel&&!atomic_load(cancel);
}
static bool empty(const vr_v2_rag_embedding_result *r){
    return r&&r->state==VR_RAG_EMBEDDING_HELD&&!r->status&&!r->body&&!r->length;
}
static void failure(vr_v2_rag_embedding_result *r,vr_error *e,unsigned status,const char *detail){
    r->state=VR_RAG_EMBEDDING_ERROR;r->status=status;
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,"%s",detail);
}
static bool depth(const char *p,size_t n){
    unsigned level=0;bool quoted=false,escape=false;
    for(size_t i=0;i<n;i++){
        char c=p[i];if(quoted){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quoted=false;continue;}
        if(c=='"')quoted=true;else if(c=='{'||c=='['){if(++level>127)return false;}
        else if(c=='}'||c==']'){if(!level)return false;--level;}
    }
    return !level&&!quoted&&!escape;
}
static bool alpha(char c){return c>='a'&&c<='z';}
static bool digit(char c){return c>='0'&&c<='9';}
static bool label(const char *p,size_t n){
    if(!n||n>63||p[0]=='-'||p[n-1]=='-'||(n>=4&&!memcmp(p,"xn--",4)))return false;
    for(size_t i=0;i<n;i++)if(!alpha(p[i])&&!digit(p[i])&&p[i]!='-')return false;
    return true;
}
static bool unreserved(char c){
    return alpha(c)||(c>='A'&&c<='Z')||digit(c)||c=='-'||c=='.'||c=='_'||c=='~';
}
/* Original embedding_endpoint allows HTTPS or HTTP loopback and appends
 * /embeddings unless path already ends with it. Existing pinned transport
 * only qualifies public HTTPS, no redirect/query/fragment or credentials;
 * hold all other forms instead of confusing policy with Rust URL errors. */
static char *endpoint(const char *raw){
    if(!raw)return NULL;
    size_t n=strnlen(raw,ENDPOINT_CAP+1U);
    if(n<=8||n>ENDPOINT_CAP||memcmp(raw,"https://",8))return NULL;
    size_t end=8,begin=8;
    while(end<n&&raw[end]!=':'&&raw[end]!='/')++end;
    size_t host_len=end-begin,last=begin;
    if(!host_len||host_len>253)return NULL;
    for(size_t i=begin;i<end;i++)if(raw[i]=='.'){
        if(!label(raw+last,i-last))return NULL;
        last=i+1;
    }
    if(last==begin||end-last<2||!label(raw+last,end-last))return NULL;
    for(size_t i=last;i<end;i++)if(!alpha(raw[i]))return NULL;
    size_t port_begin=0,port_len=0;
    if(end<n&&raw[end]==':'){
        port_begin=++end;unsigned port=0;
        while(end<n&&digit(raw[end])){
            if(end-port_begin>=5)return NULL;
            port=port*10U+(unsigned)(raw[end++]-'0');
        }
        port_len=end-port_begin;
        if(!port_len||!port||port>65535U||raw[port_begin]=='0')return NULL;
    }
    if(end<n&&raw[end]!='/')return NULL;
    size_t path_start=end,segment=end;
    for(size_t i=end;i<=n;i++){
        if(i==n||raw[i]=='/'){
            size_t len=i-segment;
            if((len==1&&raw[segment]=='.')||(len==2&&!memcmp(raw+segment,"..",2)))return NULL;
            segment=i+1;
        }else if(!unreserved(raw[i]))return NULL;
    }
    CURLU *u=curl_url();char *host=NULL,*scheme=NULL,*port=NULL,*path=NULL;char *out=NULL;
    if(!u||curl_url_set(u,CURLUPART_URL,raw,CURLU_DISALLOW_USER)||
       curl_url_get(u,CURLUPART_HOST,&host,0)||!host||strlen(host)!=host_len||memcmp(host,raw+begin,host_len)||
       curl_url_get(u,CURLUPART_SCHEME,&scheme,0)||!scheme||strcmp(scheme,"https")||
       curl_url_get(u,CURLUPART_PATH,&path,0)||!path)goto done;
    if(path_start<n?strcmp(path,raw+path_start):strcmp(path,"/"))goto done;
    CURLUcode pr=curl_url_get(u,CURLUPART_PORT,&port,0);
    if(port_len?(pr||!port||strlen(port)!=port_len||memcmp(port,raw+port_begin,port_len)):pr!=CURLUE_NO_PORT)goto done;
    static const char suffix[]="/embeddings";size_t suffix_n=sizeof(suffix)-1;
    bool existing=n-path_start>=suffix_n&&!memcmp(raw+n-suffix_n,suffix,suffix_n);
    size_t trimmed=n;if(!existing)while(trimmed>path_start&&raw[trimmed-1]=='/')--trimmed;
    size_t length=existing?n:trimmed+suffix_n;
    if(length>ENDPOINT_CAP)goto done;
    out=malloc(length+1);if(!out)goto done;
    memcpy(out,raw,existing?n:trimmed);
    if(!existing)memcpy(out+trimmed,suffix,suffix_n);
    out[length]=0;
done:
    curl_free(host);curl_free(scheme);curl_free(port);curl_free(path);if(u)curl_url_cleanup(u);
    return out;
}
static char *payload(const char *model,size_t model_n,const char *text,size_t text_n,size_t *n){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;char *out=NULL;
    if(root&&yyjson_mut_obj_add_strncpy(d,root,"encoding_format","float",5)&&
       yyjson_mut_obj_add_strncpy(d,root,"input",text,text_n)&&yyjson_mut_obj_add_strncpy(d,root,"model",model,model_n)){
        yyjson_mut_doc_set_root(d,root);out=yyjson_mut_write(d,0,n);
    }
    yyjson_mut_doc_free(d);return out;
}
typedef struct {float vector[VECTOR_MAX];bool nonnumeric,range,zero,held;} parsed_vector;
static float to_float(double n){
    if(n>(double)FLT_MAX)return INFINITY;
    if(n<-(double)FLT_MAX)return -INFINITY;
    return (float)n;
}
static bool component(const vr_json_document *d,vr_json_value v,size_t i,void *context){
    parsed_vector *p=context;double n=0;
    if(!vr_json_value_number(d,v,&n)){p->nonnumeric=true;return true;}
    float f=to_float(n);
    if(isfinite(f)&&(to_float(nextafter(n,-INFINITY))!=f||to_float(nextafter(n,INFINITY))!=f))p->held=true;
    if(!isfinite(f)||fabsf(f)>1000.0f)p->range=true;
    if(fabsf(f)>FLT_EPSILON)p->zero=false;
    if(i<VECTOR_MAX)p->vector[i]=f;
    return true;
}
static char *success_body(const parsed_vector *p,size_t count,const char *model,size_t model_n,size_t *n){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL,*vector=d?yyjson_mut_arr(d):NULL;
    char *out=NULL;if(!root||!vector)goto done;
    for(size_t i=0;i<count;i++)if(!yyjson_mut_arr_add_real(d,vector,(double)p->vector[i]))goto done;
    /* Original json! Value widens f32 into f64; numeric spelling vs Ryu and
     * raw serde decimal extraction must be differentially qualified later. */
    if(!yyjson_mut_obj_add_val(d,root,"embedding",vector)||!yyjson_mut_obj_add_strncpy(d,root,"model",model,model_n))goto done;
    yyjson_mut_doc_set_root(d,root);out=yyjson_mut_write(d,0,n);
done:
    yyjson_mut_doc_free(d);return out;
}
static bool response(const vr_subtitle_diagnostic_result *wire,const char *model,size_t model_n,
    vr_v2_rag_embedding_result *out,vr_error *e){
    vr_json_document *d=NULL;bool exact=false;size_t count=0;parsed_vector p={.zero=true};
    if(wire->model.outcome==VR_MODEL_OVERSIZED&&wire->model.status>=200&&wire->model.status<300){
        failure(out,e,502,"embedding response too large");return true;
    }
    /* Rust reqwest follows redirects by default; non-following transport
     * cannot supply exact Rust redirect result. Use only completed 2xx or
     * selected standard terminal error status receipts. */
    if(wire->model.outcome==VR_MODEL_HTTP_ERROR&&wire->raw_complete){
        const char *reason=NULL;
        switch(wire->model.status){
        case 400:reason="Bad Request";break;case 401:reason="Unauthorized";break;
        case 403:reason="Forbidden";break;case 404:reason="Not Found";break;
        case 408:reason="Request Timeout";break;case 413:reason="Payload Too Large";break;
        case 422:reason="Unprocessable Entity";break;case 429:reason="Too Many Requests";break;
        case 500:reason="Internal Server Error";break;case 502:reason="Bad Gateway";break;
        case 503:reason="Service Unavailable";break;case 504:reason="Gateway Timeout";break;
        default:break;
        }
        if(!reason)return false;
        out->state=VR_RAG_EMBEDDING_ERROR;out->status=502;
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"embedding service HTTP %ld %s",wire->model.status,reason);return true;
    }
    if(wire->model.outcome!=VR_MODEL_SUCCESS||wire->model.status<200||wire->model.status>=300||
       !wire->raw_complete||!wire->raw||wire->raw_length>VR_RAG_EMBEDDING_RESPONSE_CAP||
       fegetround()!=FE_TONEAREST||!depth(wire->raw,wire->raw_length))goto done;
    if(!wire->raw_length){failure(out,e,502,"embedding response JSON invalid");exact=true;goto done;}
    if(!vr_json_parse(wire->raw,wire->raw_length,VR_RAG_EMBEDDING_RESPONSE_CAP,&d,e)){
        /* Parser failure may be allocation/implementation disparity; only
         * qualified malformed-JSON errors may become semantic 502 later. */
        goto done;
    }
    vr_json_value root=vr_json_root_value(d),data=vr_json_object_get_last_value(d,root,"data");
    /* serde Value::pointer also accepts an object key "0", not only an array slot. */
    vr_json_value first=vr_json_value_is_object(d,data)?vr_json_object_get_last_value(d,data,"0"):vr_json_array_get_value(d,data,0);
    vr_json_value v=vr_json_object_get_last_value(d,first,"embedding");
    if(!vr_json_value_is_array(d,v)){failure(out,e,502,"embedding response vector absent");exact=true;goto done;}
    count=vr_json_value_size(d,v);
    if(!vr_json_array_visit(d,v,component,&p)||p.held)goto done;
    if(p.nonnumeric){failure(out,e,502,"embedding response contains nonnumeric values");exact=true;goto done;}
    if(count<16||count>VECTOR_MAX||p.range){failure(out,e,400,"embedding dimension or values invalid");exact=true;goto done;}
    if(p.zero){failure(out,e,400,"embedding cannot be a zero vector");exact=true;goto done;}
    out->body=success_body(&p,count,model,model_n,&out->length);
    if(!out->body||!out->length||out->length>REQUEST_CAP){free(out->body);out->body=NULL;out->length=0;goto done;}
    out->state=VR_RAG_EMBEDDING_OK;out->status=200;exact=true;
done:
    vr_json_document_free(d);vr_crypto_clear(&p,sizeof(p));return exact;
}
bool vr_v2_rag_embedding_run(vr_v2_rag_embedding_owner *owner,const vr_config *cfg,
    const atomic_bool *cancel,vr_v2_rag_embedding_result *out,vr_error *e){
    if(!current(owner,cfg,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native RAG embedding owner not qualified");return false;
    }
    if(!empty(out)||!e||!owner->frame||!owner->frame_length||owner->frame_length>REQUEST_CAP) return false;
    bool unused=false;
    if(!atomic_compare_exchange_strong(&owner->consumed,&unused,true))return false;
    vr_json_document *req=NULL;char *url=NULL,*body=NULL;size_t body_n=0;bool exact=false;
    vr_subtitle_diagnostic_result receipt={0};vr_v2_rag_embedding_result result={0};
    if(!depth(owner->frame,owner->frame_length)||!vr_json_parse(owner->frame,owner->frame_length,REQUEST_CAP,&req,e)||
       !vr_json_root_is_object(req)||vr_json_object_key_count(req,"text")!=1)goto done;
    const char *text=NULL;size_t text_n=0;
    if(!vr_json_object_string(req,"text",&text,&text_n))goto done;
    /* Config loader env_nonempty maps absent and empty consistently with
     * Rust Config. Do not inspect the credential before URL/model/text. */
    if(!cfg->embedding_endpoint){failure(&result,e,502,"embedding provider not configured");exact=true;goto done;}
    url=endpoint(cfg->embedding_endpoint);if(!url)goto done;
    if(!cfg->embedding_model){failure(&result,e,502,"RAG embedding provider selected without embedding model");exact=true;goto done;}
    if(!text_n||text_n>12000){failure(&result,e,400,"embedding input must contain at most 12000 bytes");exact=true;goto done;}
    size_t model_n=strnlen(cfg->embedding_model,MODEL_CAP+1),token_n=0;
    if(!model_n||model_n>MODEL_CAP||!owner->wire||!current(owner,cfg,cancel))goto done;
    if(cfg->embedding_api_key){token_n=strnlen(cfg->embedding_api_key,8193);if(!token_n||token_n>8192)goto done;}
    body=payload(cfg->embedding_model,model_n,text,text_n,&body_n);
    if(!body||!body_n||!current(owner,cfg,cancel))goto done;
    bool finished=vr_rag_embedding_https_post(owner->wire,url,cfg->embedding_api_key,token_n,body,body_n,cancel,&receipt,e);
    owner->attempted=receipt.attempted;owner->raw_complete=receipt.raw_complete;owner->receipt_status=receipt.model.status;
    owner->receipt_length=receipt.raw_length;owner->receipt_outcome=receipt.model.outcome;
    if(!finished||!owner->attempted||!current(owner,cfg,cancel))goto done;
    exact=response(&receipt,cfg->embedding_model,model_n,&result,e);
done:
    if(exact&&current(owner,cfg,cancel)){*out=result;result.body=NULL;}
    else{
        exact=false;
        if(owner->attempted)out->state=owner->raw_complete||owner->receipt_outcome==VR_MODEL_OVERSIZED?
            VR_RAG_EMBEDDING_RECEIPT_HELD:VR_RAG_EMBEDDING_ATTEMPT_UNKNOWN;
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native RAG embedding held");
    }
    if(result.body){vr_crypto_clear(result.body,result.length);free(result.body);}
    if(body){vr_crypto_clear(body,body_n);free(body);}
    free(url);vr_json_document_free(req);vr_subtitle_diagnostic_result_clear(&receipt);return exact;
}
