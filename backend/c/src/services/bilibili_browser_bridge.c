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
              DISABLE_ACCOUNT,CHECK_ACCOUNT} bridge_operation;
typedef struct {
    const char *handler,*method,*literal_prefix,*literal_suffix;
    bridge_operation operation;bool uuid;
} bridge_route;
/* Explicit operation subset. All other B120 intents remain held here. */
static const bridge_route operations[]={
    {"get_auth_settings","GET","/api/v1/bilibili/auth/settings","",READ_AUTH,false},
    {"put_auth_settings","PUT","/api/v1/bilibili/auth/settings","",WRITE_AUTH,false},
    {"get_publish_settings","GET","/api/v1/bilibili/publish/settings","",READ_SETTINGS,false},
    {"put_publish_settings","PUT","/api/v1/bilibili/publish/settings","",WRITE_SETTINGS,false},
    {"list_named_accounts","GET","/api/v1/bilibili/accounts","",LIST_ACCOUNTS,false},
    {"save_named_account","POST","/api/v1/bilibili/accounts","",SAVE_ACCOUNT,false},
    {"disable_named_account","DELETE","/api/v1/bilibili/accounts/","",DISABLE_ACCOUNT,true},
    {"check_named_account","POST","/api/v1/bilibili/accounts/","/check",CHECK_ACCOUNT,true}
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
       !plan->parameter_name||strcmp(plan->parameter_name,"account_id")||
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
        "meta.copyright must be 1 or 2","meta.source required for reposts","invalid Bilibili metadata flags"
    };
    for(size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i)if(!strcmp(message,allowed[i]))return true;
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
    bool typed=op->operation==WRITE_AUTH||op->operation==WRITE_SETTINGS||op->operation==SAVE_ACCOUNT;
    if(typed&&!ordinary_json(request->content_type)){
        literal(out,415U,"text/plain; charset=utf-8","Expected request with `Content-Type: application/json`");return;
    }
    if(typed&&request->body.length>BODY_CAP){
        literal(out,413U,"text/plain; charset=utf-8","Failed to buffer the request body");return;
    }
    if(typed&&request->body.length&&!request->body.bytes)return;
    const char *body=request->body.bytes?request->body.bytes:"";
    size_t n=request->body.length;char *answer=NULL;int status=501;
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
    }
    finish(out,status,answer,&error,typed);
#endif
}
