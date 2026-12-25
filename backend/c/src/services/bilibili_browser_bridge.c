#if defined(VR_WITH_BILI_BROWSER_BRIDGE) && VR_WITH_BILI_BROWSER_BRIDGE == 1 && defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
#define _POSIX_C_SOURCE 200809L
#endif
#include "videoroll/bilibili_browser_bridge.h"
#include <stdlib.h>
#include <string.h>

void vr_bili_browser_result_clear(vr_bili_browser_result *result){
    if(result){free(result->owned_body);memset(result,0,sizeof(*result));}
}
static void hold(vr_bili_browser_result *out){
    *out=(vr_bili_browser_result){.status=501U,.content_type="application/json",
        .body="{\"detail\":\"Bilibili browser bridge is not qualified\"}"};
}

#if defined(VR_WITH_BILI_BROWSER_BRIDGE) && VR_WITH_BILI_BROWSER_BRIDGE == 1
#include "videoroll/auth.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/bilibili_settings.h"
#include "videoroll/bilibili_account_control.h"
#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/bilibili_job.h"
#if defined(VR_WITH_BILI_BROWSER_EXTERNAL_READS) && VR_WITH_BILI_BROWSER_EXTERNAL_READS == 1
#if defined(VR_WITH_BILI_BROWSER_QUALIFIED_METADATA) && VR_WITH_BILI_BROWSER_QUALIFIED_METADATA == 1
#include "videoroll/bilibili_read.h"
#endif
#if defined(VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY) && VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY == 1
#include "videoroll/bilibili_discovery.h"
#endif
#endif
#if defined(VR_WITH_BILI_BROWSER_DIRECT_ADMISSION) && VR_WITH_BILI_BROWSER_DIRECT_ADMISSION == 1
#include "videoroll/bilibili_direct_enqueue.h"
#endif
#if defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
#include "videoroll/bilibili_recommend_trusted.h"
#include <time.h>
#endif
#include "videoroll/json.h"
#include "videoroll/subtitle_browser_gateway.h"
#include <stdatomic.h>
#include <stdio.h>
#include <strings.h>

#define BODY_CAP (2U*1024U*1024U)
#define HEADER_CAP 4096U
typedef struct {const char *bytes;size_t length;} gate_span;

/* No constructor exists. This translation-unit marker is not exposed as
 * a parameter, header, bool, client token or exported function. A future
 * independently reviewed ingress constructor must own the raw immutable
 * origin-form target and validated single header fields, and be the only
 * code allowed to attach this marker. Until then no instance is qualified,
 * even when the dormant source gate is explicitly compiled. */
static unsigned char qualified_ingress_authority; /* unique unexported object identity */
struct vr_bili_browser_request {
    const unsigned char *authority;
    gate_span method,raw_target,content_type,authorization,browser_token,cookie;
    gate_span body;
    const atomic_bool *cancel,*stopping;
    int64_t deadline_ms;
#if defined(VR_WITH_BILI_BROWSER_EXTERNAL_READS) && VR_WITH_BILI_BROWSER_EXTERNAL_READS == 1 && defined(VR_WITH_BILI_BROWSER_QUALIFIED_METADATA) && VR_WITH_BILI_BROWSER_QUALIFIED_METADATA == 1
    /* Independent default-account owner scope, no constructor or pointer mint. */
    const vr_bili_metadata_authority *metadata_authority;
#endif
#if defined(VR_WITH_BILI_BROWSER_EXTERNAL_READS) && VR_WITH_BILI_BROWSER_EXTERNAL_READS == 1 && defined(VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY) && VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY == 1
    /* Independent public-only work ownership, no credential authority. */
    const vr_bili_discovery_authority *discovery_authority;
#endif
#if defined(VR_WITH_BILI_BROWSER_DIRECT_ADMISSION) && VR_WITH_BILI_BROWSER_DIRECT_ADMISSION == 1 && defined(VR_WITH_BILI_BROWSER_DIRECT_TRUSTED_REVIEW) && VR_WITH_BILI_BROWSER_DIRECT_TRUSTED_REVIEW == 1
    /* Future qualified owned constructor must attach the independent
     * B163 unminted work authority; never derived from browser headers,
     * JSON, cookies or ingress-marker identity. No constructor exists. */
    const vr_review_trusted_authority *review_authority;
#endif
};

static void literal(vr_bili_browser_result *out,unsigned status,const char *type,const char *body){
    *out=(vr_bili_browser_result){.status=status,.content_type=type,.body=body};
}
static void owned(vr_bili_browser_result *out,unsigned status,char *body){
    *out=(vr_bili_browser_result){.status=status,.content_type="application/json",
        .body=body,.owned_body=body};
}
static void json_detail(vr_bili_browser_result *out,unsigned status,const char *detail){
    vr_json_document *doc=NULL;char *json=NULL;size_t length=0;vr_error error;
    if(detail&&vr_json_parse("{}",2U,4096U,&doc,&error)&&
       vr_json_object_set_string(doc,"detail",detail,strlen(detail),&error)&&vr_json_write(doc,&json,&length,&error)){
        owned(out,status,json);
    }else{
        free(json);literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");
    }
    vr_json_document_free(doc);
}
static bool single_header(gate_span h){
    if(!h.bytes||h.length>=HEADER_CAP||h.bytes[h.length]!='\0')return false;
    for(size_t i=0;i<h.length;++i){
        unsigned char c=(unsigned char)h.bytes[i];
        if(c==0U||c=='\r'||c=='\n'||c==127U||(c<32U&&c!='\t'))return false;
    }
    return true;
}
static bool mime_token(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        (c&&strchr("!#$%&'*+-.^_`|~",(int)c)!=NULL);
}
/* Conservative ordinary Axum JSON media types. Do not delegate parsing to
 * a client boolean. Obscure parameter syntax remains held as 415. */
static bool ordinary_json(gate_span v){
    if(!single_header(v)||v.length<=12U||strncasecmp(v.bytes,"application/",12U))return false;
    const char *p=v.bytes+12U,*start=p,*end=v.bytes+v.length,*plus=NULL;
    while(p<end&&*p!=';'){
        if(!mime_token((unsigned char)*p))return false;
        if(*p=='+'&&p>start)plus=p;
        ++p;
    }
    if(p==start||!(((size_t)(p-start)==4U&&!strncasecmp(start,"json",4U))||
       (plus&&p-plus==5&&!strncasecmp(plus+1,"json",4U))))return false;
    while(p<end){
        if(*p++!=';')return false;
        while(p<end&&*p==' ')++p;
        const char *key=p;while(p<end&&mime_token((unsigned char)*p))++p;
        if(p==key||p==end||*p++!='=')return false;
        if(p<end&&*p=='"'){
            ++p;const char *text=p;
            while(p<end&&*p!='"'){
                unsigned char c=(unsigned char)*p;
                if(c<32U||c>=127U||c=='\\')return false;
                ++p;
            }
            if(p==text||p==end)return false;
            ++p;
        }else{
            const char *text=p;
            while(p<end&&mime_token((unsigned char)*p))++p;
            if(p==text)return false;
        }
        if(p<end&&*p!=';')return false;
    }
    return true;
}
typedef enum {READ_AUTH,WRITE_AUTH,READ_SETTINGS,WRITE_SETTINGS,LIST_ACCOUNTS,SAVE_ACCOUNT,
              DISABLE_ACCOUNT,CHECK_ACCOUNT,READ_TYPES,READ_ME,READ_DISCOVERY,READ_JOB,
              RECOMMEND_TYPE,DIRECT_PUBLISH} bridge_operation;
typedef struct {
    const char *handler,*method,*literal_prefix,*literal_suffix;
    bridge_operation operation;bool uuid;
} bridge_route;
/* Explicit original B120 Bilibili intents. External transport, direct
 * admission and recommendation qualification are separate holds. */
static const bridge_route operations[]={
    {"get_auth_settings","GET","/api/v1/bilibili/auth/settings","",READ_AUTH,false},
    {"put_auth_settings","PUT","/api/v1/bilibili/auth/settings","",WRITE_AUTH,false},
    {"get_publish_settings","GET","/api/v1/bilibili/publish/settings","",READ_SETTINGS,false},
    {"put_publish_settings","PUT","/api/v1/bilibili/publish/settings","",WRITE_SETTINGS,false},
    {"list_named_accounts","GET","/api/v1/bilibili/accounts","",LIST_ACCOUNTS,false},
    {"save_named_account","POST","/api/v1/bilibili/accounts","",SAVE_ACCOUNT,false},
    {"disable_named_account","DELETE","/api/v1/bilibili/accounts/","",DISABLE_ACCOUNT,true},
    {"check_named_account","POST","/api/v1/bilibili/accounts/","/check",CHECK_ACCOUNT,true},
    {"get_archive_types","GET","/api/v1/bilibili/archive/types","",READ_TYPES,false},
    {"get_auth_me","GET","/api/v1/bilibili/auth/me","",READ_ME,false},
    {"bilibili_discovery","GET","/api/v1/bilibili/discovery","",READ_DISCOVERY,false},
    {"get_job","GET","/api/v1/bilibili/publish/jobs/","",READ_JOB,true},
    {"recommend_archive_type","POST","/api/v1/bilibili/archive/type/recommend","",RECOMMEND_TYPE,false},
    {"publish","POST","/api/v1/bilibili/publish","",DIRECT_PUBLISH,false}
};
static bool span_equal(gate_span actual,const char *expected){
    size_t n=strlen(expected);return actual.bytes&&actual.length==n&&!memcmp(actual.bytes,expected,n);
}
/* Compare literal raw URI only. Never reconstruct a dispatch target from
 * decoded captures; this additional narrow hold excludes flexible UUID
 * spellings and encoded path aliases until raw ingress fully qualifies. */
static bool literal_route(const vr_bili_browser_request *r,const vr_browser_gateway_plan *plan,
                          const bridge_route *op){
    if(!span_equal(r->method,op->method))return false;
    size_t path_n=r->raw_target.length;
    if(plan->query_present){
        if(!plan->query_offset||plan->query_offset>path_n||
           plan->query_length!=path_n-plan->query_offset||
           r->raw_target.bytes[plan->query_offset-1U]!='?')return false;
        path_n=plan->query_offset-1U;
    }
    if(memchr(r->raw_target.bytes,'?',path_n))return false;
    size_t p=strlen(op->literal_prefix),s=strlen(op->literal_suffix);
    if(!op->uuid){
        return plan->parameter_type==VR_SUBTITLE_PARAM_NONE&&path_n==p&&
               !memcmp(r->raw_target.bytes,op->literal_prefix,p);
    }
    if(plan->parameter_type!=VR_SUBTITLE_PARAM_UUID||plan->parameter_length!=36U||
       !plan->parameter_name||strcmp(plan->parameter_name,op->operation==READ_JOB?"job_id":"account_id")||
       path_n!=p+36U+s||memcmp(r->raw_target.bytes,op->literal_prefix,p)||
       memcmp(r->raw_target.bytes+p,plan->parameter,36U)||
       memcmp(r->raw_target.bytes+p+36U,op->literal_suffix,s))return false;
    for(size_t i=0;i<36U;++i){
        unsigned char c=(unsigned char)plan->parameter[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return plan->parameter[36]=='\0';
}
/* Original Discovery Query<refresh:bool>, default false. Decode only the
 * raw query's form keys/selected value; never use these bytes as path or URL.
 * Noncanonical malformed encodings remain held rather than forwarded. */
static int query_hex(unsigned char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='A'&&c<='F')return c-'A'+10;
    if(c>='a'&&c<='f')return c-'a'+10;
    return -1;
}
static bool query_decode(const char *raw,size_t n,char *out,size_t *length){
    size_t at=0U;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)raw[i];
        if(c=='%'){
            if(n-i<3U)return false;
            int hi=query_hex((unsigned char)raw[i+1U]),lo=query_hex((unsigned char)raw[i+2U]);
            if(hi<0||lo<0)return false;
            c=(unsigned char)(hi*16+lo);i+=2U;
        }else if(c=='+')c=' ';
        if(c==0U||c<32U||c>=127U)return false;
        out[at++]=(char)c;
    }
    out[at]='\0';*length=at;return true;
}
static unsigned discovery_refresh(const vr_bili_browser_request *r,const vr_browser_gateway_plan *p,bool *refresh,const char **detail){
    *refresh=false;*detail=NULL;if(!p->query_present)return 0U;
    if(p->query_offset>r->raw_target.length||
       p->query_length!=r->raw_target.length-p->query_offset||
       p->query_length>VR_SUBTITLE_GATEWAY_TARGET_CAP)return 501U;
    const char *raw=r->raw_target.bytes+p->query_offset;size_t n=p->query_length,pos=0U;bool seen=false;
    while(pos<n){
        size_t end=pos;while(end<n&&raw[end]!='&')++end;
        size_t eq=pos;while(eq<end&&raw[eq]!='=')++eq;
        char key[VR_SUBTITLE_GATEWAY_TARGET_CAP+1U];size_t key_n=0;
        if(!query_decode(raw+pos,eq-pos,key,&key_n))return 501U;
        if(key_n==7U&&!memcmp(key,"refresh",7U)){
            if(seen){*detail="Failed to deserialize query string: duplicate field `refresh`";return 400U;}
            seen=true;
            size_t first=eq<end?eq+1U:eq;
            char value[VR_SUBTITLE_GATEWAY_TARGET_CAP+1U];size_t value_n=0;
            if(!query_decode(raw+first,end-first,value,&value_n))return 501U;
            if(value_n==4U&&!memcmp(value,"true",4U))*refresh=true;
            else if(value_n==5U&&!memcmp(value,"false",5U))*refresh=false;
            else {*detail="Failed to deserialize query string: refresh: provided string was not `true` or `false`";return 400U;}
        }
        pos=end+1U;
    }
    return 0U;
}
/* B115's recommend implementation is noninstallable fixture-only. Do not
 * link or call that transport in a browser bridge. Port the pure original
 * TypeRecommendRequest extraction here, then keep actual provider held. */
static bool lower_uuid(const char *s,size_t n){
    if(!s||n!=36U)return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return true;
}
static unsigned recommend_preflight(const char *body,size_t n){
    vr_json_document *doc=NULL;vr_error error;
    if(!vr_json_parse(body,n,BODY_CAP,&doc,&error))
        return error.code==VR_ERROR_OUT_OF_MEMORY?500U:400U;
    unsigned status=422U;
    if(!vr_json_root_is_object(doc)||vr_json_object_key_count(doc,"task_id")>1U||
       vr_json_object_key_count(doc,"text")>1U)goto done;
    if(vr_json_object_has(doc,"task_id")&&!vr_json_object_is_null(doc,"task_id")){
        const char *id=NULL;size_t len=0;
        if(!vr_json_object_string(doc,"task_id",&id,&len))goto done;
        if(!lower_uuid(id,len)){status=501U;goto done;}
    }
    if(vr_json_object_has(doc,"text")&&!vr_json_object_is_null(doc,"text")){
        const char *text=NULL;size_t len=0;
        if(!vr_json_object_string(doc,"text",&text,&len))goto done;
        if(memchr(text,0,len)){status=501U;goto done;}
    }
    status=200U; /* qualified literal typed body, not transport authority */
done:
    vr_json_document_free(doc);return status;
}
/* No legacy external bridge fallback. Qualified metadata and discovery
 * own distinct authority and transport/cache scope; ordinary server paths
 * remain separate and unqualified. */
#if defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
/* Admission floor only, not an aggregate deadline guarantee. The future
 * owned worker must enforce this monotonic deadline through cancel and
 * own completion/cleanup before releasing the opaque request. */
static bool recommendation_budget(const vr_bili_browser_request *r,bool admission){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||
       (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    if(r->deadline_ms<=now)return false;
    return !admission||r->deadline_ms-now>=150000; /* 15s+120s plus DB margin */
}
/* Only this operation's stable public AppError messages. No dynamic
 * provider diagnostics, no expansion of other bridge error allowlists. */
static bool recommendation_message(const char *message,int status){
    static const char *const invalid[]={
        "bilibili cookie is not set","missing text (and no task summary found)",
        "当前自动处理翻译方式不支持 AI 分区推荐",
        "Index-Translate must use its own API adapter, not an OpenAI provider",
        "provider catalog exceeds configured limit","unsupported translation provider API type",
        "model maximum output must fit into context"
    };
    if(status==404)return !strcmp(message,"selected translation provider was removed")||
        !strcmp(message,"selected translation model was removed");
    if(status!=400)return false;
    for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)if(!strcmp(message,invalid[i]))return true;
    return false;
}
#endif
static bool stopped(const vr_bili_browser_request *r){
    return !r->cancel||!r->stopping||atomic_load(r->cancel)||atomic_load(r->stopping);
}
/* Only known fixed messages may escape credential-related cores. Unknown
 * error text is not returned, including future decoder/PG/transport text. */
static bool safe_business_message(const char *message){
    static const char *const allowed[]={
        "Bilibili account name must contain 1-64 letters, digits, dot, underscore or hyphen",
        "Bilibili named account requires SESSDATA and bili_jct Cookies",
        "Bilibili CSRF token invalid","invalid Bilibili Cookie header","invalid Bilibili secret",
        "invalid stored translation token","invalid account ID","Bilibili account not found",
        "selected Bilibili account does not exist","selected account is inactive or not a Bilibili account",
        "selected Bilibili account has no valid credentials","selected account credentials missing",
        "invalid Bilibili account JSON","Bilibili account credential must be an object",
        "Bilibili account Cookie is missing","empty Bilibili account Cookie",
        "Bilibili account CSRF differs from its Cookie",
        "selected Bilibili account must contain matching SESSDATA and bili_jct Cookies",
        "Bilibili account changed during verification","Bilibili account no longer active",
        "upload_workers must be 1..8","Bilibili settings are not an object","default_meta must be an object",
        "meta.title is required","meta.title must contain 1–80 characters","meta.typeid must be positive",
        "meta.tags must be an array or comma-separated text","meta.tags limited to 10",
        "meta.desc must be text","meta.source must be text","meta.dynamic must be text",
        "meta.copyright must be 1 or 2","meta.source required for reposts","invalid Bilibili metadata flags",
        "native Bilibili publisher not enabled","force_retry risks duplicate external archives; reconcile before retry",
        "unsupported Bilibili typeid_mode","reposted Bilibili video requires original source"
    };
    for(size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i)if(!strcmp(message,allowed[i]))return true;
    return false;
}
/* B89 durable admission errors already carry original AppError prefix.
 * Map fixed known public text without a second prefix. Unknown text remains
 * generic, never return a credential, path or review provider diagnostic. */
static bool direct_prefixed(const char *message,int status){
    static const char *const invalid[]={
        "invalid input: symbolic link in storage path","invalid input: publish batch does not exist",
        "invalid input: publish batch does not belong to this task",
        "invalid input: Bilibili default account is not an expected batch target"};
    static const char *const conflict[]={
        "conflict: storage key does not match task namespace","conflict: original asset does not belong to Rust task",
        "conflict: original asset is not a regular file","conflict: original asset checksum or size mismatch",
        "conflict: original asset registry identity mismatch",
        "conflict: publish batch expected_targets must be a list","conflict: publish batch target count outside 1..64",
        "conflict: invalid original publish target platform","conflict: publish target key does not match its platform/account",
        "conflict: duplicate publish target in batch","conflict: Bilibili publication requires a licensed source",
        "conflict: previous Bilibili publish belongs to a different batch; reconcile before reusing it",
        "conflict: task belongs to a native mixed publication batch","conflict: publish batch is no longer active",
        "conflict: terminal or already publishing task cannot publish again",
        "conflict: another Rust publisher already owns or completed this task","conflict: another workflow owns this task",
        "conflict: P2 dubbing job has not succeeded for this task",
        "conflict: unbatched publication history requires reconciliation before a new target batch",
        "conflict: previous Bilibili receipt requires reconciliation"};
    if(status==404)return !strcmp(message,"resource not found: Rust-owned task not found");
    const char *const *list=status==400?invalid:status==409?conflict:NULL;
    size_t count=status==400?sizeof(invalid)/sizeof(invalid[0]):
        status==409?sizeof(conflict)/sizeof(conflict[0]):0U;
    for(size_t i=0;i<count;++i)if(!strcmp(message,list[i]))return true;
    return false;
}
static void finish(vr_bili_browser_result *out,int status,char *payload,const vr_error *error,bool typed){
    if(status==200&&payload){owned(out,200U,payload);return;}
    free(payload);
    if(typed&&(status==422||status==413||
               (status==400&&!strcmp(error->message,"invalid JSON body")))){
        literal(out,(unsigned)status,"text/plain; charset=utf-8",
            status==422?"Failed to deserialize the JSON body into the target type":
            status==413?"Failed to buffer the request body":"Failed to parse the request body");
    }else if(status==400||status==404||status==409){
        char detail[sizeof(error->message)+32U];
        const char *prefix=status==400?"invalid input: ":status==404?"resource not found: ":"conflict: ";
        const char *message=safe_business_message(error->message)?error->message:
            status==400?"invalid request":status==404?"Bilibili resource not found":"Bilibili operation conflict";
        (void)snprintf(detail,sizeof(detail),"%s%s",prefix,message);json_detail(out,(unsigned)status,detail);
    }else if(status==401){
        literal(out,401U,"application/json","{\"detail\":\"not authorized\"}");
    }else if(status==502){
        literal(out,502U,"application/json","{\"detail\":\"upstream temporarily unavailable\"}");
    }else if(status==503){
        literal(out,503U,"application/json","{\"detail\":\"service temporarily unavailable\"}");
    }else if(status==501) hold(out);
    else literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");
}
#endif

void vr_bili_browser_dispatch(vr_db_pool *db,const vr_config *config,
    const vr_bili_browser_request *request,vr_bili_browser_result *out){
    if(!out)return;
    hold(out);
#if !defined(VR_WITH_BILI_BROWSER_BRIDGE) || VR_WITH_BILI_BROWSER_BRIDGE != 1
    (void)db;(void)config;(void)request;
#else
    /* No marker producer exists in this port. Do not substitute LWS path,
     * client custom header, or proof boolean for an independently qualified
     * complete raw target. No auth or DB before this ownership boundary. */
    if(!request||request->authority!=&qualified_ingress_authority||!db||!config)return;
    if(!request->method.bytes||!request->method.length||request->method.length>6U||
       !request->raw_target.bytes||!request->raw_target.length||
       request->raw_target.length>VR_SUBTITLE_GATEWAY_TARGET_CAP||
       !single_header(request->authorization)||!single_header(request->browser_token)||
       !single_header(request->cookie))return;
    vr_error error;vr_error_clear(&error);
    if(!vr_auth_request_authorized(db,config,request->authorization.bytes,
            request->browser_token.bytes,request->cookie.bytes,&error)){
        literal(out,401U,"application/json","{\"detail\":\"not authorized\"}");return;
    }
    const vr_browser_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_browser_gateway_plan plan=vr_browser_gateway_classify(&proof,
        request->method.bytes,request->method.length,request->raw_target.bytes,request->raw_target.length);
    if(plan.domain!=VR_BROWSER_DOMAIN_BILIBILI)return;
    if(plan.decision==VR_SUBTITLE_GATEWAY_OUTER_REFUSAL){json_detail(out,404U,"bilibili browser operation not found");return;}
    if(plan.decision==VR_SUBTITLE_GATEWAY_METHOD_NOT_ALLOWED){
        json_detail(out,405U,"Method Not Allowed");if(out->status==405U)out->allow=plan.allow;return;
    }
    if(plan.decision==VR_SUBTITLE_GATEWAY_TYPED_REJECT){
        literal(out,400U,"text/plain; charset=utf-8","Invalid URL: invalid account or job ID");return;
    }
    /* Inner default body semantics and unqualified aliases stay held. */
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler)return;
    const bridge_route *op=NULL;
    for(size_t i=0;i<sizeof(operations)/sizeof(operations[0]);++i)
        if(!strcmp(plan.handler,operations[i].handler)){op=&operations[i];break;}
    if(!op||!literal_route(request,&plan,op))return;
    if(stopped(request)){
        literal(out,503U,"application/json","{\"detail\":\"service temporarily unavailable\"}");return;
    }
    bool typed=op->operation==WRITE_AUTH||op->operation==WRITE_SETTINGS||op->operation==SAVE_ACCOUNT||
        op->operation==RECOMMEND_TYPE||op->operation==DIRECT_PUBLISH;
    if(typed&&!ordinary_json(request->content_type)){
        literal(out,415U,"text/plain; charset=utf-8","Expected request with `Content-Type: application/json`");return;
    }
    if(typed&&request->body.length>BODY_CAP){
        literal(out,413U,"text/plain; charset=utf-8","Failed to buffer the request body");return;
    }
    if(typed&&request->body.length&&!request->body.bytes)return;
    const char *body=request->body.bytes?request->body.bytes:"";
    size_t n=request->body.length;char *answer=NULL;int status=501;bool plain=false,refresh=false;
    if(op->operation==RECOMMEND_TYPE){
        unsigned rejected=recommend_preflight(body,n);
        if(rejected==400U||rejected==422U)literal(out,rejected,"text/plain; charset=utf-8",
            rejected==400U?"Failed to parse the request body as JSON":"Failed to deserialize the JSON body into the target type");
        else if(rejected==500U)literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");
        if(rejected!=200U)return;
#if defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
        /* No fixture transport or callback. The independent B146 fixed
         * authority/transport gate is still required and no target enables
         * either gate. Deadline floor is conservative pending worker proof. */
        if(!recommendation_budget(request,true))return;
#else
        return;
#endif
    }
    if(op->operation==READ_DISCOVERY){
        const char *detail=NULL;unsigned rejected=discovery_refresh(request,&plan,&refresh,&detail);
        if(rejected==400U&&detail)literal(out,400U,"text/plain; charset=utf-8",detail);
        if(rejected)return;
    }
    vr_error_clear(&error);
    /* All execution routes here are dormant, not LWS route registration.
     * Future qualified orchestration must also use a bounded owned worker
     * for blocking DB/provider work, with cancellation/cleanup proof. */
    switch(op->operation){
        case READ_AUTH:status=vr_bilibili_auth_settings(db,NULL,0U,&answer,&error);break;
        case WRITE_AUTH:status=vr_bilibili_auth_settings(db,body,n,&answer,&error);break;
        case READ_SETTINGS:status=vr_bilibili_settings(db,NULL,0U,&answer,&error);break;
        case WRITE_SETTINGS:status=vr_bilibili_settings(db,body,n,&answer,&error);break;
        case LIST_ACCOUNTS:status=(int)vr_bilibili_accounts_read(db,request->cancel,&answer);break;
        case SAVE_ACCOUNT:status=vr_bilibili_named_account_save(db,body,n,&answer,&error);break;
        case DISABLE_ACCOUNT:status=vr_bilibili_named_account_disable(db,plan.parameter,&answer,&error);break;
        case CHECK_ACCOUNT:status=vr_bilibili_named_account_check(db,plan.parameter,request->cancel,
            request->stopping,request->deadline_ms,&answer,&error);break;
        case READ_JOB:status=(int)vr_bilibili_job_read(db,plan.parameter,request->cancel,&answer);break;
#if defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
        case RECOMMEND_TYPE:
            status=vr_bili_recommend_trusted(db,body,n,request->cancel,request->stopping,&answer,&plain,&error);
            /* Do not expose late/cancelled response. This cannot undo a
             * provider attempt/usage; aggregate worker cancellation is held. */
            if(stopped(request)||!recommendation_budget(request,false)){
                free(answer);literal(out,503U,"application/json","{\"detail\":\"service temporarily unavailable\"}");return;
            }
            break;
#else
        case RECOMMEND_TYPE:return;
#endif
#if defined(VR_WITH_BILI_BROWSER_EXTERNAL_READS) && VR_WITH_BILI_BROWSER_EXTERNAL_READS == 1 && defined(VR_WITH_BILI_BROWSER_QUALIFIED_METADATA) && VR_WITH_BILI_BROWSER_QUALIFIED_METADATA == 1
        case READ_TYPES:case READ_ME:
            status=vr_bilibili_metadata_read_qualified(db,op->operation==READ_TYPES,request->metadata_authority,
                request->cancel,request->stopping,request->deadline_ms,&answer,&error);break;
#else
        case READ_TYPES:case READ_ME:return;
#endif
#if defined(VR_WITH_BILI_BROWSER_EXTERNAL_READS) && VR_WITH_BILI_BROWSER_EXTERNAL_READS == 1 && defined(VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY) && VR_WITH_BILI_BROWSER_QUALIFIED_DISCOVERY == 1
        case READ_DISCOVERY:
            status=(int)vr_bilibili_discovery_qualified(db,refresh,request->discovery_authority,
                request->cancel,request->stopping,request->deadline_ms,&answer);break;
#else
        case READ_DISCOVERY:(void)refresh;return;
#endif
#if defined(VR_WITH_BILI_BROWSER_DIRECT_ADMISSION) && VR_WITH_BILI_BROWSER_DIRECT_ADMISSION == 1
        case DIRECT_PUBLISH:
            /* No arbitrary review callback or fixture. Trusted mode is
             * separate from the existing cached/blocked/disabled path;
             * if configured but authority is not qualified, never fallback. */
#if defined(VR_WITH_BILI_BROWSER_DIRECT_TRUSTED_REVIEW) && VR_WITH_BILI_BROWSER_DIRECT_TRUSTED_REVIEW == 1
            if(!vr_review_trusted_binding_allowed(request->review_authority))return;
            status=vr_bili_direct_enqueue_trusted(db,config,body,n,request->review_authority,request->cancel,
                &answer,&plain,&error);
#else
            status=vr_bili_direct_enqueue(db,config,body,n,request->cancel,NULL,NULL,&answer,&plain,&error);
#endif
            break;
#else
        case DIRECT_PUBLISH:return;
#endif
    }
    if(op->operation==READ_JOB&&answer&&
       ((status==404&&!strcmp(answer,"{\"detail\":\"resource not found: job not found\"}"))||
        (status==503&&!strcmp(answer,"{\"detail\":\"service unavailable: Bilibili receipt timestamp exceeds qualified bounds\"}")))){
        owned(out,(unsigned)status,answer);return;
    }
    if((op->operation==DIRECT_PUBLISH||op->operation==RECOMMEND_TYPE)&&plain&&(status==400||status==422)){
        free(answer);literal(out,(unsigned)status,"text/plain; charset=utf-8",status==400?
            "Failed to parse the request body as JSON":"Failed to deserialize the JSON body into the target type");return;
    }
#if defined(VR_WITH_BILI_BROWSER_RECOMMEND) && VR_WITH_BILI_BROWSER_RECOMMEND == 1
    if(op->operation==RECOMMEND_TYPE&&recommendation_message(error.message,status)){
        char detail[sizeof(error.message)+32U];
        (void)snprintf(detail,sizeof(detail),"%s%s",status==400?"invalid input: ":"resource not found: ",error.message);
        free(answer);json_detail(out,(unsigned)status,detail);return;
    }
#endif
    if(op->operation==DIRECT_PUBLISH&&direct_prefixed(error.message,status)){
        free(answer);json_detail(out,(unsigned)status,error.message);return;
    }
    finish(out,status,answer,&error,typed);
#endif
}
