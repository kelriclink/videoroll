#define _POSIX_C_SOURCE 200809L
#include "videoroll/publish_review_social_draft.h"
#include "videoroll/model_client.h"
#include "videoroll/crypto.h"
#include "subtitle_request.h"
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define REVIEW_FLOOR 10000U
#define REVIEW_CEILING 120000U
#define REVIEW_RESPONSE_MAX 65536U
#define REVIEW_PROMPT_MAX (256U*1024U)
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool fail(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",s);return false;}
static bool distinct(const char *self,const char *init){
    char a[128],b[128];ssize_t n=readlink(self,a,sizeof(a)),m=readlink(init,b,sizeof(b));
    return n>0&&m>0&&n<(ssize_t)sizeof(a)&&m<(ssize_t)sizeof(b)&&(n!=m||memcmp(a,b,(size_t)n));
}
static bool root_owned(const char *root){
    static const char prefix[]="/tmp/vr-b129-review-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||strlen(root)>96U||strlen(root)<=sizeof(prefix)-1U||
       strchr(root+sizeof(prefix)-1U,'/'))return false;
    struct stat st;
    return lstat(root,&st)==0&&S_ISDIR(st.st_mode)&&st.st_uid==geteuid()&&(st.st_mode&0777U)==0700U;
}
bool vr_review_fixture_validate(const vr_review_fixture_context *c,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT) || VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    (void)c;(void)cancel;return fail(e,"social publication review fixture not qualified");
#endif
    char id[37];
    if(!c||!c->database||!c->marker||!vr_subtitle_uuid(c->marker,strlen(c->marker),id)||strcmp(id,c->marker)||
       !c->model_port||c->model_port>65535U||!active(cancel)||
       !distinct("/proc/self/ns/net","/proc/1/ns/net")||!distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")||!root_owned(c->storage_root))
        return fail(e,"social publication review fixture not qualified");
    /* Additional independent owned Unix PG/socket/container and root
     * identity proof is mandatory. Marker itself cannot authorize real DB. */
    vr_db_result *r=NULL;vr_db_transaction *tx=NULL;const char *m=c->marker;
    bool ok=vr_db_transaction_begin(c->database,&tx,e)&&vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,e);
    vr_db_result_free(r);r=NULL;
    if(ok)ok=vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,e);
    vr_db_result_free(r);r=NULL;
    if(ok)ok=vr_db_transaction_query(tx,
       "SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS(SELECT 1 FROM app_settings "
       " WHERE key='b129.synthetic.social-review' AND value_json=to_jsonb($1::text))",1,&m,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return ok||fail(e,"social publication review database not qualified");
}
bool vr_review_fixture_transport(void *opaque,const vr_model_provider *p,const char *body,size_t length,size_t max,uint64_t timeout,
    const atomic_bool *cancel,vr_model_result *out,vr_error *e){
    if(!out)return false;memset(out,0,sizeof(*out));
    const vr_review_fixture_context *c=opaque;
    if(!vr_review_fixture_validate(c,cancel,e)||!p||!body||!length||length>REVIEW_PROMPT_MAX||max!=REVIEW_RESPONSE_MAX||
       timeout<REVIEW_FLOOR||timeout>REVIEW_CEILING)return fail(e,"review transport request not qualified");
    char expected[96];int n=snprintf(expected,sizeof(expected),"http://127.0.0.1:%u/v1/chat/completions",c->model_port);
    if(n<0||(size_t)n>=sizeof(expected)||!p->endpoint||strcmp(p->endpoint,expected)||
       (p->api_key_length&&(!p->api_key||p->api_key_length!=strlen(VR_REVIEW_FIXTURE_TOKEN)||memcmp(p->api_key,VR_REVIEW_FIXTURE_TOKEN,p->api_key_length))))
       return fail(e,"review transport destination/token not qualified");
    vr_model_client *client=NULL;bool observed=false;
    if(!vr_model_client_start(p->endpoint,p->api_key,p->api_key_length,body,length,max,timeout,&client,e))goto done;
    struct timespec start,now;if(clock_gettime(CLOCK_MONOTONIC,&start)!=0)goto done;
    while(vr_model_client_result(client)->outcome==VR_MODEL_PENDING){
        if(!active(cancel)||clock_gettime(CLOCK_MONOTONIC,&now)!=0||
           (int64_t)now.tv_sec-(int64_t)start.tv_sec>(int64_t)(timeout/1000U)+2)goto done;
        if(!vr_model_client_poll(client,100U,e))goto done;
    }
    const vr_model_result *result=vr_model_client_result(client);if(!result||!active(cancel))goto done;
    switch(result->outcome){
        case VR_MODEL_SUCCESS:case VR_MODEL_TRANSPORT_ERROR:case VR_MODEL_HTTP_ERROR:
        case VR_MODEL_OVERSIZED:case VR_MODEL_READ_ERROR:case VR_MODEL_INVALID_JSON:break;
        default:goto done; /* local/cancel/pending: no fabricated receipt */
    }
    *out=*result;out->envelope=NULL;
    if(result->outcome==VR_MODEL_SUCCESS){
        if(!result->envelope)goto done;
        size_t bytes=0;char *raw=yyjson_write(result->envelope,0,&bytes);
        if(!raw||!bytes||bytes>max){free(raw);goto done;}
        out->envelope=yyjson_read(raw,bytes,0);vr_crypto_clear(raw,bytes);free(raw);
        if(!out->envelope)goto done;
    }
    if(!vr_review_fixture_validate(c,cancel,e))goto done;
    observed=true;
done:
    if(client)vr_model_client_cancel(client);
    vr_model_client_free(client);
    if(!observed){yyjson_doc_free(out->envelope);memset(out,0,sizeof(*out));return fail(e,"review transport has no confirmed terminal provider outcome");}
    return true;
}
int vr_publish_social_review_draft(void *opaque,vr_db_pool *db,const vr_config *cfg,const char *task,const char *meta,
    const atomic_bool *cancel,vr_error *e){
    const vr_review_fixture_context *c=opaque;
#if !defined(VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT) || VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    (void)c;(void)db;(void)cfg;(void)task;(void)meta;(void)cancel;
    fail(e,"generic social publication review is not enabled");return 501;
#endif
    if(!c||db!=c->database||!cfg||!cfg->storage_root||!c->storage_root||strcmp(cfg->storage_root,c->storage_root)||
       !vr_review_fixture_validate(c,cancel,e))return 501;
    return vr_publish_review_ensure_social_approved(db,cfg->storage_root,task,meta,c,cancel,e);
}
