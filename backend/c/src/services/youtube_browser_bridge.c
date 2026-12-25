#include "videoroll/youtube_browser_bridge.h"
#include <stdlib.h>
#include <string.h>

void vr_youtube_browser_result_clear(vr_youtube_browser_result *result){
    if(result){free(result->owned_body);memset(result,0,sizeof(*result));}
}
static void hold(vr_youtube_browser_result *out){
    *out=(vr_youtube_browser_result){.status=501U,.content_type="application/json",
        .body="{\"detail\":\"YouTube browser bridge is not qualified\"}"};
}
#if defined(VR_WITH_YOUTUBE_BROWSER_BRIDGE) && VR_WITH_YOUTUBE_BROWSER_BRIDGE == 1
#include "videoroll/auth.h"
#include "videoroll/json.h"
#include "videoroll/subtitle_browser_gateway.h"
#include "videoroll/youtube_sources.h"
#include <stdatomic.h>
#include <stdio.h>
#include <strings.h>
#define BODY_CAP (2U*1024U*1024U)
#define HEADER_CAP 4096U
typedef struct {const char *bytes;size_t length;} gate_span;

/* Private authority object; no constructor/producer. A later independently
 * reviewed gate must capture immutable complete raw target, method, body
 * and validated single headers before creating an object here. A path
 * header, client boolean, decoded URI or unrelated domain token is not proof. */
static unsigned char ingress_authority;
struct vr_youtube_browser_request {
    const unsigned char *authority;
    gate_span method,raw_target,content_type,authorization,browser_token,cookie,body;
    const atomic_bool *cancel,*stopping;
};
static void literal(vr_youtube_browser_result *out,unsigned status,const char *type,const char *body){
    *out=(vr_youtube_browser_result){.status=status,.content_type=type,.body=body};
}
static void owned(vr_youtube_browser_result *out,unsigned status,char *body){
    *out=(vr_youtube_browser_result){.status=status,.content_type="application/json",
        .body=body,.owned_body=body};
}
static void json_detail(vr_youtube_browser_result *out,unsigned status,const char *detail){
    vr_json_document *doc=NULL;char *json=NULL;size_t n=0;vr_error error;
    if(detail&&vr_json_parse("{}",2U,4096U,&doc,&error)&&
       vr_json_object_set_string(doc,"detail",detail,strlen(detail),&error)&&vr_json_write(doc,&json,&n,&error))
        owned(out,status,json);
    else{free(json);literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");}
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
/* Ordinary conservative MIME forms, never an opaque caller bool. Unsupported
 * exotic parameter syntax is a hold; no newly admitted type. */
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
            const char *text=p;while(p<end&&mime_token((unsigned char)*p))++p;
            if(p==text)return false;
        }
        if(p<end&&*p!=';')return false;
    }
    return true;
}
typedef enum {LIST,CREATE,INGEST,SCAN_ID,SCAN_START,SCAN_IDENTITY,PATCH,DELETE} operation_kind;
typedef struct {
    const char *handler,*method,*prefix,*suffix;
    operation_kind kind;bool uuid,external;
} bridge_route;
static const bridge_route routes[]={
    {"list_sources","GET","/api/v1/youtube/sources","",LIST,false,false},
    {"create_source","POST","/api/v1/youtube/sources","",CREATE,false,true},
    {"ingest_single","POST","/api/v1/youtube/ingest","",INGEST,false,false},
    {"scan_source_by_row_id","POST","/api/v1/youtube/sources/","/scan",SCAN_ID,true,true},
    {"start_source_scan","POST","/api/v1/youtube/sources/","/scan/start",SCAN_START,true,true},
    {"scan_source","POST","/api/v1/youtube/scan","",SCAN_IDENTITY,false,true},
    {"patch_source","PATCH","/api/v1/youtube/sources/","",PATCH,true,false},
    {"delete_source","DELETE","/api/v1/youtube/sources/","",DELETE,true,false}
};
static bool same(gate_span actual,const char *expected){
    size_t n=strlen(expected);return actual.bytes&&actual.length==n&&!memcmp(actual.bytes,expected,n);
}
/* Literal raw comparison only, never reassemble a decoded identifier. The
 * path copied for legacy service API is the original bounded raw slice. */
static bool literal_path(const vr_youtube_browser_request *r,const vr_browser_gateway_plan *plan,
                         const bridge_route *route,char path[VR_SUBTITLE_GATEWAY_PATH_CAP]){
    if(!same(r->method,route->method))return false;
    size_t n=r->raw_target.length;
    if(plan->query_present){
        if(!plan->query_offset||plan->query_offset>n||plan->query_length!=n-plan->query_offset||
           r->raw_target.bytes[plan->query_offset-1U]!='?')return false;
        n=plan->query_offset-1U;
    }
    if(n>=VR_SUBTITLE_GATEWAY_PATH_CAP||memchr(r->raw_target.bytes,'?',n))return false;
    size_t p=strlen(route->prefix),s=strlen(route->suffix);
    if(!route->uuid){
        if(plan->parameter_type!=VR_SUBTITLE_PARAM_NONE||n!=p||memcmp(r->raw_target.bytes,route->prefix,p))
            return false;
    }else{
        if(plan->parameter_type!=VR_SUBTITLE_PARAM_UUID||plan->parameter_length!=36U||
           !plan->parameter_name||strcmp(plan->parameter_name,"id")||n!=p+36U+s||
           memcmp(r->raw_target.bytes,route->prefix,p)||
           memcmp(r->raw_target.bytes+p,plan->parameter,36U)||
           memcmp(r->raw_target.bytes+p+36U,route->suffix,s)||plan->parameter[36]!='\0')return false;
        for(size_t i=0;i<36U;++i){
            unsigned char c=(unsigned char)plan->parameter[i];
            if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
            else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
        }
    }
    memcpy(path,r->raw_target.bytes,n);path[n]='\0';return true;
}
static bool stopped(const vr_youtube_browser_request *r){
    return !r->cancel||!r->stopping||atomic_load(r->cancel)||atomic_load(r->stopping);
}
static void plain_reject(vr_youtube_browser_result *out,unsigned status){
    switch(status){
        case 400:literal(out,400U,"text/plain; charset=utf-8","Failed to parse the request body as JSON");break;
        case 413:literal(out,413U,"text/plain; charset=utf-8","Failed to buffer the request body: length limit exceeded");break;
        case 415:literal(out,415U,"text/plain; charset=utf-8","Expected request with `Content-Type: application/json`");break;
        case 422:literal(out,422U,"text/plain; charset=utf-8","Failed to deserialize the JSON body into the target type");break;
        default:literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");break;
    }
}
static bool safe_message(const char *m){
    static const char *const allowed[]={
        "source not found","scan_interval_minutes must be 1..1440","scan_limit must be 1..200",
        "unsupported source license","invalid YouTube license","YouTube video was imported by the original V1 service",
        "source is missing or already being scanned","YouTube source scan lease lost",
        "YouTube source scan lease lost before finish","YouTube source scan claim expired",
        "YouTube source ID malformed","YouTube source ID is malformed","invalid YouTube source ID",
        "source_type must be channel or playlist","source_type and source_id are required",
        "since must be an RFC3339 timestamp","proof URL too long","invalid YouTube video URL"
    };
    for(size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i)if(!strcmp(m,allowed[i]))return true;
    return false;
}
static void business_error(vr_youtube_browser_result *out,const vr_error *e,bool asynchronous){
    unsigned status=e->code==VR_ERROR_INVALID_ARGUMENT?400U:e->code==VR_ERROR_NOT_FOUND?404U:
        e->code==VR_ERROR_CONFLICT?409U:e->code==VR_ERROR_UNAVAILABLE?(asynchronous?503U:502U):500U;
    if(status==400U||status==404U||status==409U){
        const char *prefix=status==400U?"invalid input: ":status==404U?"resource not found: ":"conflict: ";
        const char *message=safe_message(e->message)?e->message:
            status==400U?"invalid YouTube input":status==404U?"source not found":"YouTube operation conflict";
        char detail[sizeof(e->message)+32U];(void)snprintf(detail,sizeof(detail),"%s%s",prefix,message);
        json_detail(out,status,detail);
    }else if(status==503U)literal(out,503U,"application/json","{\"detail\":\"scan worker temporarily unavailable\"}");
    else if(status==502U)literal(out,502U,"application/json","{\"detail\":\"upstream temporarily unavailable\"}");
    else literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");
}
#endif

void vr_youtube_browser_dispatch(vr_db_pool *db,const vr_config *config,
    const vr_youtube_browser_request *request,vr_youtube_browser_result *out){
    if(!out)return;
    hold(out);
#if !defined(VR_WITH_YOUTUBE_BROWSER_BRIDGE) || VR_WITH_YOUTUBE_BROWSER_BRIDGE != 1
    (void)db;(void)config;(void)request;
#else
    if(!request||request->authority!=&ingress_authority||!db||!config)return;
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
    vr_browser_gateway_plan plan=vr_browser_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    if(plan.domain!=VR_BROWSER_DOMAIN_YOUTUBE)return;
    if(plan.decision==VR_SUBTITLE_GATEWAY_OUTER_REFUSAL){json_detail(out,404U,"youtube browser operation not found");return;}
    if(plan.decision==VR_SUBTITLE_GATEWAY_METHOD_NOT_ALLOWED){
        json_detail(out,405U,"Method Not Allowed");if(out->status==405U)out->allow=plan.allow;return;
    }
    if(plan.decision==VR_SUBTITLE_GATEWAY_TYPED_REJECT){
        literal(out,400U,"text/plain; charset=utf-8","Invalid URL: invalid YouTube source ID");return;
    }
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler)return;
    const bridge_route *route=NULL;
    for(size_t i=0;i<sizeof(routes)/sizeof(routes[0]);++i)
        if(!strcmp(plan.handler,routes[i].handler)){route=&routes[i];break;}
    char path[VR_SUBTITLE_GATEWAY_PATH_CAP];
    if(!route||!literal_path(request,&plan,route,path))return;
    /* Inner-only GET get_one is never an allowed operation. */
    if(stopped(request)){literal(out,503U,"application/json","{\"detail\":\"service temporarily unavailable\"}");return;}
    bool post=!strcmp(route->method,"POST"),patch=route->kind==PATCH;
    bool typed=post||patch,asynchronous=route->kind==SCAN_START;
    if(typed&&!single_header(request->content_type))return;
    if(typed&&request->body.length&&!request->body.bytes)return;
    const char *body=request->body.bytes?request->body.bytes:"";
    size_t n=request->body.length;
    if(post){
        unsigned rejected=vr_youtube_post_preflight(route->handler,path,body,n,
            ordinary_json(request->content_type),request->content_type.length!=0U);
        if(rejected){
            if(rejected==404U)json_detail(out,404U,"youtube browser operation not found");
            else plain_reject(out,rejected);
            return;
        }
    }else if(patch){
        /* UUID path rejection precedes MIME/JSON. */
        if(!vr_youtube_sources_mutation_path_valid(path)){
            literal(out,400U,"text/plain; charset=utf-8","Invalid URL: invalid YouTube source ID");return;
        }
        if(!ordinary_json(request->content_type)){plain_reject(out,415U);return;}
        if(n>BODY_CAP){plain_reject(out,413U);return;}
    }
    if(route->kind==DELETE&&!vr_youtube_sources_mutation_path_valid(path)){
        literal(out,400U,"text/plain; charset=utf-8","Invalid URL: invalid YouTube source ID");return;
    }
#if !defined(VR_WITH_YOUTUBE_BROWSER_SOURCE_IO) || VR_WITH_YOUTUBE_BROWSER_SOURCE_IO != 1
    /* A separately qualified external source/scan lifecycle is mandatory.
       Create may invoke resolution; all scan/start variants can launch work.
       Do not reach those service functions even if the bridge alone compiles. */
    if(route->external)return;
#endif
    char *json=NULL;size_t length=0U;bool okay=false,deduped=false,plain=false;
    unsigned mutation_status=500U;vr_error_clear(&error);
    switch(route->kind){
        case LIST:okay=vr_youtube_sources_list_json(db,&json,&length,&error);break;
        case INGEST:okay=vr_youtube_ingest_json(db,body,n,&deduped,&json,&length,&error);break;
        case PATCH:okay=vr_youtube_sources_patch_json(db,path,body,n,&json,&length,&mutation_status,&plain,&error);break;
        case DELETE:okay=vr_youtube_sources_delete_json(db,path,&json,&length,&error);break;
#if defined(VR_WITH_YOUTUBE_BROWSER_SOURCE_IO) && VR_WITH_YOUTUBE_BROWSER_SOURCE_IO == 1
        case CREATE:okay=vr_youtube_sources_create_json(db,config,body,n,&json,&length,&error);break;
        case SCAN_ID:okay=vr_youtube_sources_scan_json(db,config,path,body,n,&json,&length,&error);break;
        case SCAN_START:okay=vr_youtube_sources_scan_start_json(db,config,path,body,n,&json,&length,&error);break;
        case SCAN_IDENTITY:okay=vr_youtube_sources_scan_identity_json(db,config,body,n,&json,&length,&error);break;
#else
        case CREATE:case SCAN_ID:case SCAN_START:case SCAN_IDENTITY:return;
#endif
    }
    if(!okay){
        free(json);
        if(patch&&plain)plain_reject(out,mutation_status);
        else business_error(out,&error,asynchronous);
        return;
    }
    if(!json||!length||length>BODY_CAP||memchr(json,0,length)||json[length]!='\0'){
        free(json);literal(out,500U,"application/json","{\"detail\":\"internal server error\"}");return;
    }
    unsigned status=asynchronous?202U:route->kind==INGEST&&!deduped?201U:200U;
    owned(out,status,json);
#endif
}
