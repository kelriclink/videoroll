#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_worker_observed_draft.h"
#include "videoroll/bili_subtitle_continuation_draft.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/agent_verification.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include "bilibili_native_authority.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <yyjson.h>
#define JSON_MAX (2U*1024U*1024U)
struct vr_bili_worker_proof {
    char marker[37],task[37],workflow[37],job[37],lease[37],generation[16],batch[37];
    char original[37],account[37],cookie_fp[65],binding_hash[65],flow_hash[65],meta_hash[65],started_at[96];
    unsigned parts,attempts;int32_t generation_number;
    bool prepared,marked,marker_attempted,observer_attempted,optional_subtitle_admitted;
};
static bool enabled(void){
#if defined(VR_BILI_PRODUCTION_WORKER) || (defined(VR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER == 1)
    return true;
#else
    return false;
#endif
}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){
    unsigned char b[16];if(!s||strlen(s)!=36U||!vr_agent_uuid_parse(s,36,b))return false;
    char out[37];int n=snprintf(out,sizeof(out),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    return n==36&&!strcmp(out,s);
}
static bool digest(const char *s){
    if(!s||strlen(s)!=64U)return false;
    for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
#ifndef VR_BILI_PRODUCTION_WORKER
static bool distinct(const char *a,const char *b){
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
}
static bool isolated(const char *m){return uuid(m)&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt");}
#else
static bool isolated(const char *m){return uuid(m);}
#endif
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool row(vr_db_result *r){return vr_db_result_rows(r)==1U;}
static bool col(vr_db_result *r,size_t i,const char *s){const char *v=row(r)?vr_db_result_value(r,0,i,NULL):NULL;return v&&!strcmp(v,s);}
static bool copy(vr_db_result *r,size_t i,char *out,size_t cap,bool nullable){
    size_t n=0;const char *v=row(r)?vr_db_result_value(r,0,i,&n):NULL;
    if(!v){if(nullable){*out=0;return true;}return false;}
    if(!n||n>=cap||memchr(v,0,n))return false;
    memcpy(out,v,n);out[n]=0;return true;
}
static bool changed(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    unsigned long count=0;return q(tx,sql,n,p,r,e)&&vr_db_result_affected_rows(*r,&count)&&count==1U;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    return q(tx,sql,n,p,r,e);
}
static bool marker(vr_db_transaction *tx,const char *m,vr_db_result **r,vr_error *e){
#ifdef VR_BILI_PRODUCTION_WORKER
    return q(tx,"SELECT " VR_BILI_NATIVE_LEASE_SQL "$1::uuid)",1,&m,r,e)&&col(*r,0,"t");
#else
    return q(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS("
        "SELECT 1 FROM app_settings WHERE key='b137.synthetic.bili-worker' AND value_json=to_jsonb($1::text))",1,&m,r,e)&&col(*r,0,"t");
#endif
}
static bool begin(vr_db_pool *db,const char *m,const atomic_bool *c,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return enabled()&&db&&active(c)&&isolated(m)&&vr_db_transaction_begin(db,tx,e)&&
       q(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&q(*tx,"SET LOCAL lock_timeout='2s'",0,NULL,r,e)&&marker(*tx,m,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;return ok;}
static vr_bili_worker_view view(const vr_bili_worker_proof *p){
    return(vr_bili_worker_view){p->task,p->workflow,p->job,p->original,*p->account?p->account:NULL,*p->cookie_fp?p->cookie_fp:NULL,
        p->flow_hash,p->meta_hash,p->parts,p->optional_subtitle_admitted};
}
void vr_bili_worker_proof_free(vr_bili_worker_proof *p){if(p){vr_crypto_clear(p,sizeof(*p));free(p);}}
static bool subtitle_disabled(vr_db_transaction *tx,const char *job,vr_db_result **r,vr_error *e){
    const char *env=getenv("VIDEOROLL_V2_BILIBILI_SUBTITLES");
    if(env&&(!strcmp(env,"false")||!strcmp(env,"0")))return true;
    /* Hold optional enabled/no-configuration until the real subtitle
     * savepoint/pin/enqueue continuation is qualified. No false skip. */
    return q(tx,"SELECT COALESCE((SELECT value_json->'subtitle_sync_enabled'='false'::jsonb FROM app_settings WHERE key='bilibili.publish'),false)"
        " OR COALESCE((SELECT value_json->'enabled'='false'::jsonb FROM app_settings WHERE key='bilibili.subtitle_sync.'||$1::text),false)",1,&job,r,e)&&col(*r,0,"t");
}
static bool subtitle_registry_ready(const char *marker){
#if defined(VR_BILI_PRODUCTION_WORKER) || (defined(VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE) && VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE == 1)
    return vr_bili_subtitle_enqueue_ready_draft(marker);
#else
    (void)marker;return false;
#endif
}
static bool subtitle_admission(vr_db_transaction *tx,vr_bili_worker_proof *p,bool capture,bool started,vr_db_result **r,vr_error *e){
    if(capture)p->optional_subtitle_admitted=subtitle_registry_ready(p->marker);
    /* Once the independent optional operator was admitted and marker is
     * durable, do not strand a confirmed archive because optional state
     * or authority changed. Settlement contains its own savepoint. */
    if(p->optional_subtitle_admitted&&(started||subtitle_registry_ready(p->marker)))return true;
    return subtitle_disabled(tx,p->job,r,e);
}
/* Lock Task -> workflow -> stage job -> original publish job -> Python
 * operation inbox. At capture derive identities and digests only from
 * exact existing direct intent. Later compare every snapshot before effects. */
static bool owned(vr_db_transaction *tx,vr_bili_worker_proof *p,bool capture,bool started,vr_db_result **r,vr_error *e){
    if(!q(tx,"SELECT id,active_publish_batch_id::text FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND source_license::text<>'unknown'"
       " AND status::text='publishing' AND stopped_status IS NULL FOR UPDATE",1,(const char *const[]){p->task},r,e)||!row(*r))return false;
    char batch[37]={0};
    if(!copy(*r,1,batch,sizeof(batch),true)||(*batch&&!uuid(batch)))return false;
    if(capture)memcpy(p->batch,batch,sizeof(batch));else if(strcmp(batch,p->batch))return false;
    if(*batch&&(!q(tx,"SELECT id FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid AND state='active' FOR UPDATE",
        2,(const char *const[]){batch,p->task},r,e)||!row(*r)))return false;
    if(!q(tx,"SELECT configuration->'bilibili_direct_v1'->>'publish_job_id',configuration->'bilibili_direct_v1'->>'account_id',"
       " configuration->'bilibili_direct_v1'->>'cookie_fingerprint',encode(sha256(convert_to((configuration->'bilibili_direct_v1')::text,'UTF8')),'hex'),"
       " CASE WHEN jsonb_typeof(configuration->'bilibili_direct_v1'->'parts')='array' THEN jsonb_array_length(configuration->'bilibili_direct_v1'->'parts')::text END"
       " FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer AND state='running' AND current_stage='publish'"
       " AND jsonb_typeof(configuration->'bilibili_direct_v1')='object' AND octet_length(configuration::text)<=2097152"
       " AND NOT configuration ? 'bilibili_auto_job_id' AND NOT COALESCE(configuration->'parallel_echo'='true'::jsonb,false)"
       " AND NOT COALESCE(configuration->'parallel_youdub'='true'::jsonb,false) AND NOT configuration ? 'post_publish_p2' FOR UPDATE",
       3,(const char *const[]){p->workflow,p->task,p->generation},r,e)||!row(*r))return false;
    char original[37],account[37],fp[65],hash[65],part[4];
    if(!copy(*r,0,original,sizeof(original),false)||!uuid(original)||!copy(*r,1,account,sizeof(account),true)||
       (*account&&!uuid(account))||!copy(*r,2,fp,sizeof(fp),true)||(*account&&!digest(fp))||(!*account&&*fp)||
       !copy(*r,3,hash,sizeof(hash),false)||!digest(hash)||!copy(*r,4,part,sizeof(part),false)||
       (strcmp(part,"1")&&strcmp(part,"2")))return false;
    unsigned parts=(unsigned)(part[0]-'0');
    if(capture){memcpy(p->original,original,37);memcpy(p->account,account,strlen(account)+1U);
        memcpy(p->cookie_fp,fp,strlen(fp)+1U);memcpy(p->flow_hash,hash,65);p->parts=parts;}
    else if(strcmp(p->original,original)||strcmp(p->account,account)||strcmp(p->cookie_fp,fp)||strcmp(p->flow_hash,hash)||p->parts!=parts)return false;
    const char *j[]={p->job,p->task,p->workflow,p->generation,p->lease};
    if(!q(tx,"SELECT attempts::text FROM vr2_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND workflow_id=$3::uuid AND generation=$4::integer"
       " AND stage='publish' AND state='running' AND lease_token=$5::uuid AND isfinite(lease_until) AND lease_until>now() AND lease_until>clock_timestamp()"
       " AND operation_key='vr2:'||$3::uuid::text||':publish:'||$4::integer::text AND max_attempts=1 FOR UPDATE",5,j,r,e)||!row(*r))return false;
    char attempt[16];if(!copy(*r,0,attempt,sizeof(attempt),false))return false;
    unsigned long n=strtoul(attempt,NULL,10);if(n!=1U)return false;
    if(capture)p->attempts=(unsigned)n;else if(p->attempts!=n)return false;
    const char *pj[]={p->original,p->task,*p->account?p->account:NULL};
    if(!q(tx,"SELECT encode(sha256(convert_to(meta_json::text,'UTF8')),'hex'),started_at::text FROM publish_jobs p"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND platform::text='bilibili' AND state::text='submitting'"
       " AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=p.task_id AND " VR_BILI_DIRECT_SCOPE ")"
       " AND account_id IS NOT DISTINCT FROM $3::uuid AND bili_account_id IS NOT DISTINCT FROM $3::uuid"
       " AND operation_key='publish-job:'||$1::uuid::text AND lease_owner='rust-v2' AND isfinite(lease_until) AND lease_until>clock_timestamp()"
       " AND finished_at IS NULL AND octet_length(meta_json::text)<=2097152"
       " AND COALESCE(aid,'')='' AND COALESCE(bvid,'')='' AND COALESCE(external_id,'')='' AND COALESCE(external_url,'')='' FOR UPDATE",
       3,pj,r,e)||!row(*r))return false;
    char mh[65],at[96];if(!copy(*r,0,mh,sizeof(mh),false)||!digest(mh)||!copy(*r,1,at,sizeof(at),true))return false;
    if(capture){if(*at)return false;memcpy(p->meta_hash,mh,65);}
    else if(strcmp(p->meta_hash,mh)||(started?strcmp(p->started_at,at)!=0:*at!=0))return false;
    if(!q(tx,"SELECT id FROM operation_inbox WHERE operation_key='publish-job:'||$1::uuid::text AND runtime_engine='python'"
       " AND status='processing' AND lease_owner='rust-v2' AND lease_token IS NULL AND completed_at IS NULL"
       " AND isfinite(lease_until) AND lease_until>clock_timestamp() FOR UPDATE",1,(const char *const[]){p->original},r,e)||!row(*r))return false;
    return subtitle_admission(tx,p,capture,started,r,e);
}
bool vr_bili_worker_capture_draft(vr_db_pool *db,const char *m,const vr_bili_worker_item *item,
    const atomic_bool *cancel,vr_bili_worker_proof **out,vr_error *e){
    if(!out||*out)return hold(e,"Bilibili Worker proof output must be empty");
    if(!enabled()||!isolated(m)||!item||!uuid(item->task)||!uuid(item->workflow)||!uuid(item->job)||!uuid(item->lease_token))
        return hold(e,"Bilibili observed Worker proof not qualified");
#ifdef VR_BILI_PRODUCTION_WORKER
    if(strcmp(m,item->lease_token))return hold(e,"Bilibili native claim does not match stage lease");
#endif
    vr_bili_worker_proof *p=calloc(1,sizeof(*p));vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!p)goto done;
    memcpy(p->marker,m,37);memcpy(p->task,item->task,37);memcpy(p->workflow,item->workflow,37);memcpy(p->job,item->job,37);memcpy(p->lease,item->lease_token,37);
    p->generation_number=item->generation;
    if(snprintf(p->generation,sizeof(p->generation),"%" PRId32,item->generation)<1)goto done;
    if(!begin(db,m,cancel,&tx,&r,e)||!owned(tx,p,true,false,&r,e)||!active(cancel))goto done;
    p->prepared=true;*out=p;p=NULL;ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);vr_bili_worker_proof_free(p);
    return ok?true:hold(e,"Bilibili direct nonbatch ownership or optional continuation not qualified");
}
static bool visible(vr_db_pool *db,const char *m,vr_bili_worker_proof *p,bool started,const atomic_bool *c,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=begin(db,m,c,&tx,&r,e)&&owned(tx,p,false,started,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
bool vr_bili_worker_mark_started_draft(vr_db_pool *db,const char *m,vr_bili_worker_proof *p,
    vr_bili_worker_preflight preflight,void *context,const atomic_bool *cancel,vr_error *e){
    if(!enabled()||!p||!m||strcmp(m,p->marker)||!p->prepared||p->marker_attempted||p->marked||!preflight||!visible(db,m,p,false,cancel,e))
        return hold(e,"Bilibili observed mark-start proof not qualified");
    vr_bili_worker_view snapshot=view(p);
    char binding[65]={0};
    if(!preflight(context,&snapshot,binding,cancel,e)||binding[64]!=0||!digest(binding)||!active(cancel))return hold(e,"Bilibili account/review/media/creator upload preflight not qualified");
    memcpy(p->binding_hash,binding,sizeof(binding));p->marker_attempted=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(db,m,cancel,&tx,&r,e)||!owned(tx,p,false,false,&r,e)||!active(cancel))goto done;
    if(!q(tx,"UPDATE publish_jobs SET started_at=COALESCE(started_at,now()),lease_owner='rust-v2',lease_until=now()+interval '48 hours',"
       " heartbeat_at=now(),upload_active=true,updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid AND state='submitting' AND started_at IS NULL RETURNING started_at::text",
       2,(const char *const[]){p->original,p->task},&r,e)||!copy(r,0,p->started_at,sizeof(p->started_at),false))goto done;
    if(!changed(tx,"UPDATE operation_inbox SET lease_until=now()+interval '48 hours',heartbeat_at=now(),lease_owner='rust-v2',updated_at=now()"
       " WHERE operation_key='publish-job:'||$1::uuid::text AND runtime_engine='python' AND status='processing' AND lease_owner='rust-v2'",
       1,(const char *const[]){p->original},&r,e)||!active(cancel)||!marker(tx,m,&r,e)||!commit(&tx,e))goto done;
    p->marked=true;ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return ok?true:hold(e,"Bilibili durable start marker could not be confirmed");
}
bool vr_bili_worker_progress_draft(vr_db_pool *db,const char *m,vr_bili_worker_proof *p,
    uint64_t before,uint64_t done,uint64_t total,bool upload_active,const atomic_bool *cancel,vr_error *e){
    if(!enabled()||!p||!m||strcmp(m,p->marker)||!p->marked||p->observer_attempted)return hold(e,"Bilibili progress proof not qualified");
    uint64_t sum=before>UINT64_MAX-done?UINT64_MAX:before+done;
    uint64_t scaled=sum>UINT64_MAX/100U?UINT64_MAX:sum*100U;
    uint64_t pct=scaled/(total?total:1U);if(pct>100U)pct=100U;
    char value[8];(void)snprintf(value,sizeof(value),"%" PRIu64,pct);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(db,m,cancel,&tx,&r,e)||!owned(tx,p,false,true,&r,e)||!active(cancel))goto done;
    if(!changed(tx,"UPDATE publish_jobs SET upload_active=$3::boolean,upload_progress=GREATEST(upload_progress,$4::integer),heartbeat_at=now(),updated_at=now()"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND state='submitting'",
       4,(const char *const[]){p->original,p->task,upload_active?"true":"false",value},&r,e)||!marker(tx,m,&r,e)||!commit(&tx,e))goto done;
    ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok?true:hold(e,"Bilibili progress lease lost");
}

static const char *str(yyjson_val *v){
    if(!yyjson_is_str(v))return NULL;
    const char *s=yyjson_get_str(v);return s&&strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool val_is(yyjson_val *obj,const char *key,const char *expected){
    const char *v=str(yyjson_obj_get(obj,key));return v&&!strcmp(v,expected);
}
static bool bvid_valid(const char *s){
    if(!s||strlen(s)<3U||strlen(s)>32U||strncmp(s,"BV",2))return false;
    for(size_t i=2;s[i];i++){unsigned char c=(unsigned char)s[i];if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||strchr("-_.~",c)))return false;}
    return true;
}
static bool positive_aid(const char *s){
    if(!s||!*s)return false;
    uint64_t n=0;
    for(size_t i=0;s[i];i++){
        unsigned char c=(unsigned char)s[i];if(c<'0'||c>'9'||n>((uint64_t)INT64_MAX-(c-'0'))/10U)return false;
        n=n*10U+(uint64_t)(c-'0');
    }
    return n>0U;
}
static bool safe_value(yyjson_val *v,unsigned depth){
    if(depth>=127U)return false;
    if(yyjson_is_real(v)&&!isfinite(yyjson_get_real(v)))return false;
    if(yyjson_is_str(v)&&!str(v))return false;
    if(yyjson_is_obj(v)){
        yyjson_val *key,*item;size_t i,n;
        static const char *const blocked[]={"cookie","cookie_enc","csrf","bili_jct","sessdata","secrets_encrypted","api_key","api_key_enc","authorization","password","token","lease_token"};
        yyjson_obj_foreach(v,i,n,key,item){
            const char *k=str(key);if(!k)return false;
            for(size_t j=0;j<sizeof(blocked)/sizeof(*blocked);j++)if(!strcasecmp(k,blocked[j]))return false;
            if(!safe_value(item,depth+1U))return false;
        }
    }else if(yyjson_is_arr(v)){
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!safe_value(item,depth+1U))return false;
    }
    return true;
}
static bool top_fields(yyjson_val *v){
    static const char *const keys[]={"confirmed","native_bilibili","external_id","bvid","aid","parts","submitted_meta",
        "shared_dub_title_prefix","original_title_prefix","activity","tag_analysis","typeid","publication_binding","collection","collection_sync"};
    if(!yyjson_is_obj(v))return false;
    bool seen[sizeof(keys)/sizeof(*keys)]={0};yyjson_val *k,*item;size_t i,n;
    yyjson_obj_foreach(v,i,n,k,item){
        (void)item;const char *s=str(k);if(!s)return false;
        size_t j=0;for(;j<sizeof(keys)/sizeof(*keys);j++)if(!strcmp(s,keys[j]))break;
        if(j==sizeof(keys)/sizeof(*keys)||seen[j])return false;seen[j]=true;
    }
    return true;
}
typedef struct {char bvid[33],aid[32];char *meta,*receipt,*result;bool has_aid;} confirmed;
static void confirmed_clear(confirmed *c){free(c->meta);free(c->receipt);free(c->result);memset(c,0,sizeof(*c));}
static bool build_confirmed(const vr_bili_worker_proof *p,const vr_bili_worker_observation *obs,confirmed *c,vr_error *e){
    if(!obs->receipt_json||!obs->receipt_length||obs->receipt_length>JSON_MAX)return false;
    yyjson_doc *d=yyjson_read(obs->receipt_json,obs->receipt_length,0);yyjson_mut_doc *out=NULL;vr_json_document *m=NULL;
    char *rawmeta=NULL,*canonical=NULL;bool ok=false;size_t n=0,cn=0;
    if(!d)goto done;
    yyjson_val *v=yyjson_doc_get_root(d);
    if(!top_fields(v)||!safe_value(v,0)||!yyjson_is_true(yyjson_obj_get(v,"confirmed"))||!yyjson_is_true(yyjson_obj_get(v,"native_bilibili")))goto done;
    const char *bv=str(yyjson_obj_get(v,"bvid"));
    yyjson_val *parts=yyjson_obj_get(v,"parts");
    if(!bvid_valid(bv)||!val_is(v,"external_id",bv)||!yyjson_is_uint(parts)||yyjson_get_uint(parts)!=p->parts)goto done;
    memcpy(c->bvid,bv,strlen(bv)+1U);
    yyjson_val *aid=yyjson_obj_get(v,"aid");
    if(aid&&!yyjson_is_null(aid)){
        const char *value=str(aid);
        if(value){if(strlen(value)>=sizeof(c->aid)||!positive_aid(value))goto done;memcpy(c->aid,value,strlen(value)+1U);}
        else if(yyjson_is_uint(aid)&&yyjson_get_uint(aid)>0&&yyjson_get_uint(aid)<=(uint64_t)INT64_MAX)
            (void)snprintf(c->aid,sizeof(c->aid),"%" PRIu64,yyjson_get_uint(aid));
        else if(yyjson_is_sint(aid)&&yyjson_get_sint(aid)>0)(void)snprintf(c->aid,sizeof(c->aid),"%" PRId64,yyjson_get_sint(aid));
        else goto done;
        c->has_aid=true;
    }
    yyjson_val *binding=yyjson_obj_get(v,"publication_binding"),*account=yyjson_obj_get(binding,"account_id");
    if(!yyjson_is_obj(binding)||yyjson_obj_size(binding)!=2U||!val_is(binding,"credential_sha256",p->binding_hash)||
       (*p->account?(!str(account)||strcmp(str(account),p->account)):!yyjson_is_null(account)))goto done;
    yyjson_val *meta=yyjson_obj_get(v,"submitted_meta");
    if(!yyjson_is_obj(meta)||(rawmeta=yyjson_val_write(meta,0,&n))==NULL||
       vr_bili_prepared_meta(rawmeta,n,&c->meta,e)!=200||
       !vr_json_parse(rawmeta,n,JSON_MAX,&m,e)||!vr_json_write_canonical(m,JSON_MAX,&canonical,&cn,e)||
       strcmp(canonical,c->meta))goto done;
    /* Exact original mark_confirmed projection, not all stage diagnostics.
     * Full actual stage result is separately preserved. */
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *r=yyjson_mut_obj(out);
    if(!r||!yyjson_mut_obj_add_strcpy(out,r,"bvid",c->bvid)||
       !(c->has_aid?yyjson_mut_obj_add_strcpy(out,r,"aid",c->aid):yyjson_mut_obj_add_null(out,r,"aid"))||
       !yyjson_mut_obj_add_bool(out,r,"native_bilibili",true)||!yyjson_mut_obj_add_bool(out,r,"confirmed",true)||
       !yyjson_mut_obj_add_uint(out,r,"parts",p->parts))goto done;
    static const char *const optional[]={"activity","typeid","tag_analysis"};
    for(size_t i=0;i<sizeof(optional)/sizeof(*optional);i++){
        yyjson_val *value=yyjson_obj_get(v,optional[i]);if(yyjson_is_obj(value)&&!yyjson_mut_obj_add_val(out,r,optional[i],yyjson_val_mut_copy(out,value)))goto done;
    }
    yyjson_mut_doc_set_root(out,r);c->receipt=yyjson_mut_write(out,0,NULL);
    c->result=yyjson_write(d,0,NULL);ok=c->receipt&&c->result&&strlen(c->result)<=JSON_MAX;
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(d);vr_json_document_free(m);free(rawmeta);free(canonical);
    if(!ok)confirmed_clear(c);return ok;
}
static bool settle_batch(vr_db_transaction *tx,const vr_bili_worker_proof *p,bool success,vr_db_result **r,vr_error *e){
    if(!*p->batch)return true;
    const char *args[]={p->task,p->batch,success?"succeeded":"failed"};
    if(!changed(tx,"UPDATE publish_batches SET state=$3,finished_at=now(),updated_at=now()"
        " WHERE id=$2::uuid AND task_id=$1::uuid AND state='active' AND finished_at IS NULL",3,args,r,e)||
       !changed(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,available_at,status)"
        " VALUES(gen_random_uuid(),'workflow.publish.finished','publish_batch',$2::uuid::text,'rust.publish.batch_finished',"
        " jsonb_build_object('args',jsonb_build_array($2::uuid,$3::text,$1::uuid)),"
        " 'workflow-publish-finished:'||$2::uuid::text||':'||$3::text,now(),'native_pending')",3,args,r,e))return false;
    return !success||changed(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,available_at,status)"
        " VALUES(gen_random_uuid(),'publish.cleanup','publish_batch',$2::uuid::text,'rust.publish.cleanup',"
        " jsonb_build_object('args',jsonb_build_array($1::uuid,$2::uuid)),'publish-cleanup:'||$2::uuid::text,"
        " now()+interval '24 hours','native_pending')",2,args,r,e);
}
static bool settle_confirmed(vr_db_transaction *tx,const vr_bili_worker_proof *p,const confirmed *c,const atomic_bool *cancel,vr_db_result **r,vr_error *e){
    char url[96];int n=snprintf(url,sizeof(url),"https://www.bilibili.com/video/%s",c->bvid);
    if(n<1||(size_t)n>=sizeof(url))return false;
    const char *a[]={p->original,p->task,c->has_aid?c->aid:NULL,c->bvid,url,c->receipt,c->meta,p->started_at};
    if(!changed(tx,"UPDATE publish_jobs SET state='published',aid=$3,bvid=$4,external_id=$4,external_url=$5,response_json=$6::jsonb,"
       " meta_json=CASE WHEN jsonb_typeof(meta_json->'meta')='object' THEN jsonb_set(meta_json,'{meta}',$7::jsonb) ELSE meta_json||$7::jsonb END,"
       " upload_active=false,upload_progress=100,lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),finished_at=now(),updated_at=now()"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND state='submitting' AND started_at=$8::timestamptz",8,a,r,e)||
       !changed(tx,"UPDATE operation_inbox SET status='completed',result_json=$2::jsonb,completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now()"
       " WHERE operation_key='publish-job:'||$1::uuid::text AND runtime_engine='python' AND status='processing' AND lease_owner='rust-v2'",
       2,(const char *const[]){p->original,c->receipt},r,e))return false;
    /* Original scheduler: after mark_confirmed and before task/stage
     * success/cleanup, optional subtitle enqueue with isolated savepoint.
     * Keep the outer savepoint to recover B162 HELD as optional failure
     * (including lost operator authority or inner savepoint error).
     * If even outer rollback/release fails, do not claim commit. */
#if defined(VR_BILI_PRODUCTION_WORKER) || (defined(VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE) && VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE == 1)
    if(p->optional_subtitle_admitted){
        vr_bili_subtitle_enqueue_item item={p->task,p->workflow,p->job,p->lease,p->original,p->generation_number};
        if(!command(tx,"SAVEPOINT bili_subtitle_bridge_optional",0,NULL,r,e))return false;
        vr_bili_subtitle_enqueue_result result=vr_bili_subtitle_enqueue_optional_draft(tx,p->marker,&item,cancel,e);
        if(result==VR_BILI_SUBTITLE_HELD){
            if(!command(tx,"ROLLBACK TO SAVEPOINT bili_subtitle_bridge_optional",0,NULL,r,e))return false;
        }else if(result!=VR_BILI_SUBTITLE_SKIPPED&&result!=VR_BILI_SUBTITLE_ENQUEUED&&result!=VR_BILI_SUBTITLE_DEFERRED){
            return false;
        }
        if(!command(tx,"RELEASE SAVEPOINT bili_subtitle_bridge_optional",0,NULL,r,e))return false;
        /* Optional failure never rolls back the confirmed archive. No
         * invented subtitle state or cleanup failure. */
        vr_error_clear(e);
    }
#else
    (void)cancel;
#endif
    /* Only a confirmed single-target batch owns a durable cleanup handoff. */
    if(!settle_batch(tx,p,true,r,e)||!changed(tx,"UPDATE tasks SET status='published'::task_status,error_code=NULL,error_message=NULL,updated_at=now()"
       " WHERE id=$1::uuid AND status<>'canceled'::task_status",1,(const char *const[]){p->task},r,e)||
       !changed(tx,"UPDATE vr2_jobs SET state='succeeded',result=$1::jsonb,last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
       " WHERE id=$2::uuid AND lease_token=$3::uuid AND state='running'",3,(const char *const[]){c->result,p->job,p->lease},r,e)||
       !changed(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.succeeded',jsonb_build_object('stage','publish','result',$3::jsonb))",
       3,(const char *const[]){p->workflow,p->job,c->result},r,e))return false;
    /* settle_batch just inserted this batch's delayed cleanup in this transaction.
     * Record delegation, not deletion. Never adopt a pre-existing cleanup job.
     * Non-batch publications have no such owner and follow the normal cursor. */
    if(*p->batch){
        const char *handoff[]={p->workflow,p->task,p->generation,p->batch};
        return changed(tx,"WITH receipt AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
            " request_json,max_attempts,runtime_engine,status,attempt_count,started_at,finished_at,result_json)"
            " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'cleanup',$3::int,'vr2:'||$1::uuid::text||':cleanup:'||$3::int::text,"
            " '{}',5,'rust-v2','succeeded',1,now(),now(),jsonb_build_object('delegated_to','publish-cleanup:'||$4::uuid::text))"
            " RETURNING id,workflow_id,result_json), events AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " SELECT gen_random_uuid(),workflow_id,id,kind,details FROM receipt CROSS JOIN LATERAL (VALUES"
            " ('job.claimed',jsonb_build_object('stage','cleanup','executor','c-bilibili-outbox')),"
            " ('job.succeeded',jsonb_build_object('stage','cleanup','result',result_json)),"
            " ('workflow.succeeded','{}'::jsonb)) event(kind,details))"
            " UPDATE vr2_workflows SET current_stage='cleanup',state='succeeded',updated_at=now()"
            " WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::int AND state='running' AND current_stage='publish'",
            4,handoff,r,e);
    }
    /* Scheduler insert_job uses idempotent operation key, but reject a
     * conflicting pre-existing nonmatching cleanup operation instead of
     * advancing an arbitrary row. */
    if(!command(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'cleanup',$3::integer,'vr2:'||$1::uuid::text||':cleanup:'||$3::integer::text,'{}'::jsonb,5,'rust-v2')"
       " ON CONFLICT(operation_key) DO NOTHING",3,(const char *const[]){p->workflow,p->task,p->generation},r,e))return false;
    if(!q(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE operation_key='vr2:'||$1::uuid::text||':cleanup:'||$3::integer::text"
       " AND workflow_id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer AND stage='cleanup' AND state='pending')",
       3,(const char *const[]){p->workflow,p->task,p->generation},r,e)||!col(*r,0,"t"))return false;
    return changed(tx,"UPDATE vr2_workflows SET current_stage='cleanup',updated_at=now() WHERE id=$1::uuid AND state='running' AND current_stage='publish'",1,(const char *const[]){p->workflow},r,e);
}
static bool bounded_error(const char *s){
    if(!s||!*s)return false;
    size_t n=strlen(s);if(n>8192U)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 c;U8_NEXT((const uint8_t*)s,i,(int32_t)n,c);if(c<0)return false;}
    return true;
}
static bool settle_rejected(vr_db_transaction *tx,const vr_bili_worker_proof *p,const char *message,vr_db_result **r,vr_error *e){
    const char *const fields[]={p->original,p->task,p->workflow,p->job,p->lease,message};
    if(!changed(tx,"UPDATE publish_jobs SET state='failed',upload_active=false,lease_owner=NULL,lease_until=NULL,"
       " heartbeat_at=now(),finished_at=now(),updated_at=now(),response_json=jsonb_build_object('confirmed',false,'error',$6::text)"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND state='submitting'"
       " AND EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$3::uuid AND id=$4::uuid AND lease_token=$5::uuid)",6,fields,r,e)||
       !changed(tx,"UPDATE operation_inbox SET status='completed',completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now(),"
       " result_json=jsonb_build_object('confirmed',false,'error',$2::text) WHERE operation_key='publish-job:'||$1::uuid::text"
       " AND runtime_engine='python' AND status='processing' AND lease_owner='rust-v2'",2,(const char *const[]){p->original,message},r,e)||
       !changed(tx,"UPDATE vr2_jobs SET state='failed',last_error=$3,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
       " WHERE id=$1::uuid AND lease_token=$2::uuid AND state='running'",3,(const char *const[]){p->job,p->lease,message},r,e)||
       !settle_batch(tx,p,false,r,e)||!changed(tx,"UPDATE tasks SET status='failed'::task_status,error_code='PUBLISH_FAILED',error_message=$2,updated_at=now()"
       " WHERE id=$1::uuid AND status='publishing'",2,(const char *const[]){p->task,message},r,e)||
       !changed(tx,"UPDATE vr2_workflows SET state='failed',last_error=$2,updated_at=now() WHERE id=$1::uuid AND state='running'",
       2,(const char *const[]){p->workflow,message},r,e))return false;
    return changed(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.failed',jsonb_build_object('stage','publish','error',$3::text))",
       3,(const char *const[]){p->workflow,p->job,message},r,e);
}
bool vr_bili_worker_fail_before_start(vr_db_pool *db,const char *m,vr_bili_worker_proof *p,const atomic_bool *cancel,vr_error *e){
    if(!p||!m||strcmp(m,p->marker)||!p->prepared||p->marked||p->marker_attempted)return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool ok=begin(db,m,cancel,&tx,&r,e)&&owned(tx,p,false,false,&r,e)&&active(cancel)&&
        settle_rejected(tx,p,"Bilibili publication failed local or creator-center preflight; no archive was submitted",&r,e)&&commit(&tx,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool settle_uncertain(vr_db_transaction *tx,const vr_bili_worker_proof *p,const char *message,const char *m,vr_db_result **r,vr_error *e){
    /* Original Scheduler::fail marks irreversible Publish UNKNOWN with
     * repeat-error queue ledger, no retry/stage recreation. */
    bool paused=false;
    if(!vr_worker_record_bili_publish_failure_draft(tx,p->task,p->workflow,p->job,p->lease,p->generation,m,message,&paused,e))return false;
    char seconds[16],attempts[16];
    unsigned exponent=p->attempts>5U?5U:p->attempts;
    unsigned delay=15U*(1U<<exponent);if(delay>900U)delay=900U;
    (void)snprintf(seconds,sizeof(seconds),"%u",delay);(void)snprintf(attempts,sizeof(attempts),"%u",p->attempts);
    if(!changed(tx,"UPDATE vr2_jobs SET state='unknown',last_error=left($2::text,2000),lease_token=NULL,lease_until=NULL,"
       " available_at=now()+($3::bigint*interval '1 second'),updated_at=now(),finished_at=now()"
       " WHERE id=$1::uuid AND state='running' AND lease_token=$4::uuid",4,
       (const char *const[]){p->job,message,seconds,p->lease},r,e))return false;
    static const char details[]="{\"recovery\":\"unknown\",\"error\":\"native publisher outcome unknown; verify Bilibili before retry\",\"native_bilibili\":true,\"confirmed\":false,\"verify_platform_before_retry\":true}";
    if(!changed(tx,"UPDATE publish_jobs SET state='unknown',upload_active=false,lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),"
       " finished_at=COALESCE(finished_at,now()),response_json=CASE WHEN response_json IS NULL THEN $2::jsonb"
       " WHEN jsonb_typeof(response_json)='object' THEN response_json||jsonb_build_object('previous_response',response_json)||$2::jsonb"
       " ELSE jsonb_build_object('previous_response',response_json)||$2::jsonb END,updated_at=now()"
       " WHERE id=$1::uuid AND task_id=$3::uuid AND state='submitting' AND platform::text='bilibili'",
       3,(const char *const[]){p->original,details,p->task},r,e)||
       !changed(tx,"UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json IS NULL THEN $2::jsonb"
       " ELSE jsonb_build_object('previous_result',result_json)||$2::jsonb END,completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now()"
       " WHERE operation_key='publish-job:'||$1::uuid::text AND runtime_engine='python' AND status='processing' AND lease_owner='rust-v2'",
       2,(const char *const[]){p->original,details},r,e)||
       !settle_batch(tx,p,false,r,e)||!changed(tx,"UPDATE tasks SET status='failed'::task_status,error_code='PUBLISH_OUTCOME_UNKNOWN',"
       " error_message='Bilibili outcome uncertain: verify the archive on the platform before retry',updated_at=now()"
       " WHERE id=$1::uuid AND runtime_owner='rust' AND status='publishing'::task_status",1,(const char *const[]){p->task},r,e)||
       !changed(tx,"UPDATE vr2_workflows SET state='unknown',last_error=left($2::text,2000),updated_at=now()"
       " WHERE id=$1::uuid AND state='running'",2,(const char *const[]){p->workflow,message},r,e))return false;
    return changed(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.unknown',"
       " jsonb_build_object('stage','publish','attempts',$3::integer,'state','unknown','auto_paused',$4::boolean,'error',left($5::text,800)))",
       5,(const char *const[]){p->workflow,p->job,attempts,paused?"true":"false",message},r,e);
}
bool vr_bili_worker_finish_draft(vr_db_pool *db,const char *m,vr_bili_worker_proof *p,
    vr_bili_worker_observer observer,void *context,const atomic_bool *cancel,vr_error *e){
    if(!enabled()||!p||!m||strcmp(m,p->marker)||!p->marked||p->observer_attempted||!observer||!visible(db,m,p,true,cancel,e))
        return hold(e,"Bilibili observed receipt proof not qualified");
    p->observer_attempted=true;vr_bili_worker_view snapshot=view(p);
    vr_bili_worker_observation obs={0};confirmed c={0};vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!observer(context,&snapshot,p->started_at,&obs,cancel,e)||!active(cancel))goto done;
    if(obs.outcome==VR_BILI_OBS_CONFIRMED){
        if(obs.safe_error||!build_confirmed(p,&obs,&c,e))goto done;
    }else if(obs.outcome==VR_BILI_OBS_UNCERTAIN||obs.outcome==VR_BILI_OBS_REJECTED){
        if(obs.receipt_json||obs.receipt_length||!bounded_error(obs.safe_error))goto done;
    }else goto done;
    if(!begin(db,m,cancel,&tx,&r,e)||!owned(tx,p,false,true,&r,e)||!active(cancel))goto done;
    bool settled=obs.outcome==VR_BILI_OBS_CONFIRMED?settle_confirmed(tx,p,&c,cancel,&r,e):
        obs.outcome==VR_BILI_OBS_REJECTED?settle_rejected(tx,p,obs.safe_error,&r,e):settle_uncertain(tx,p,obs.safe_error,m,&r,e);
    if(!settled||!active(cancel)||
#ifndef VR_BILI_PRODUCTION_WORKER
       !marker(tx,m,&r,e)||
#endif
       !commit(&tx,e))goto done;
    ok=true;
done:
    if(obs.receipt_json){if(obs.receipt_length<=JSON_MAX)vr_crypto_clear(obs.receipt_json,obs.receipt_length);free(obs.receipt_json);}
    confirmed_clear(&c);vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return ok?true:hold(e,"Bilibili observed receipt transaction could not be confirmed; never retry submission");
}
