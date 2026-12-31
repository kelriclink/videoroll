#define _GNU_SOURCE
#include "videoroll/bilibili_worker_wire_bridge.h"
#include "videoroll/bilibili_wire_draft.h"
#include "videoroll/bili_subtitle_continuation_draft.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/publish_review.h"
#include "videoroll/storage.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/agent_verification.h"
#include "videoroll/download_reuse.h"
#include "bilibili_direct_private.h"
#include <unicode/utf8.h>
#include "videoroll/crypto.h"
#include "bili_worker_credential_sink.h"
#include "bilibili_native_authority.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>
#define MAX_JSON (2U*1024U*1024U)
#define MAX_FILE (UINT64_C(80)*1024U*1024U*1024U)
typedef struct {int fd;struct stat st;char *key,*title;char checksum[65];vr_bili_wire_upload uploaded;} media;
typedef struct {
    vr_db_pool *db;const vr_config *cfg;const char *marker;const vr_bili_worker_item *item;
    const vr_bili_worker_wire_prerequisites *ops;const atomic_bool *cancel;
    vr_bili_worker_proof *proof;
    char original[37],account[37],fingerprint[65],configuration[65],metadata[65],binding[65],started[96],generation[16];
    char *meta,*payload,*receipt;size_t receipt_length;
    media parts[2],cover;unsigned count,worker_count,index;uint64_t before,total;
    bool upload_gate,submit_gate,marker_confirmed,terminal,confirmed,observer_used,optional_subtitle_admitted;
    bool cover_attempted,cover_wire_active,cover_done,rejected,activity_active;
    bool predict;
    uint32_t original_type,predicted;
    bool fixture;
    const char *safe_error;
    int64_t deadline;
} bridge;
static bool enabled(void){
#ifdef VR_BILI_PRODUCTION_WORKER
    return true;
#else
    return false;
#endif
}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static int64_t milliseconds(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool alive(bridge *b){
    int64_t now=milliseconds();return (b->fixture||enabled())&&now>=0&&now<b->deadline&&(!b->cancel||!atomic_load(b->cancel));
}
static bool digest(const char *s){if(!s||strlen(s)!=64U)return false;for(size_t i=0;i<64U;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool copy(char *out,size_t cap,const char *s){if(!s||strlen(s)>=cap)return false;memcpy(out,s,strlen(s)+1U);return true;}
static const char *str(yyjson_val *v){const char *s=yyjson_is_str(v)?yyjson_get_str(v):NULL;return s&&strlen(s)==yyjson_get_len(v)?s:NULL;}
static bool eq(yyjson_val *v,const char *s){const char *x=str(v);return x&&!strcmp(x,s);}
/* Original storage.rs native_key_task: recognized category plus parsed
 * owner UUID may never address a foreign task. Source bridge qualifies
 * only recognized category + exact canonical same-owner + nonempty leaf;
 * ambiguous/legacy/unsupported UUID spellings remain held. */
static bool task_key(const char *task,const char *key){
    if(!task||!key||strlen(task)!=36U||strncmp(key,"v2/",3U)||!vr_storage_key_valid(key,strlen(key)))return false;
    const char *category=key+3U,*split=strchr(category,'/');if(!split)return false;
    static const char *const recognized[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    size_t n=(size_t)(split-category);bool known=false;
    for(size_t i=0;i<sizeof(recognized)/sizeof(*recognized);i++)if(strlen(recognized[i])==n&&!memcmp(category,recognized[i],n))known=true;
    if(!known)return false;
    const char *owner=split+1U,*leaf=strchr(owner,'/');unsigned char a[16],b[16];
    return leaf&&leaf[1]&&(size_t)(leaf-owner)==36U&&!memcmp(owner,task,36U)&&
       vr_agent_uuid_parse(owner,36U,a)&&vr_agent_uuid_parse(task,36U,b)&&!memcmp(a,b,sizeof(a));
}
static bool same_file(media *m){
    struct stat a;if(m->fd<0||fstat(m->fd,&a)!=0)return false;
    return S_ISREG(a.st_mode)&&a.st_dev==m->st.st_dev&&a.st_ino==m->st.st_ino&&a.st_size==m->st.st_size&&
       a.st_mtim.tv_sec==m->st.st_mtim.tv_sec&&a.st_mtim.tv_nsec==m->st.st_mtim.tv_nsec&&
       a.st_ctim.tv_sec==m->st.st_ctim.tv_sec&&a.st_ctim.tv_nsec==m->st.st_ctim.tv_nsec;
}
static bool cover_named_current(bridge *b,vr_error *e){
    if(!b->cover.key||!task_key(b->item->task,b->cover.key)||!same_file(&b->cover))return false;
    uint64_t bytes=0;int fd=vr_storage_open_file(b->cfg->storage_root,b->cover.key,&bytes,e);
    if(fd<0)return false;media name=b->cover;name.fd=fd;
    bool same=bytes==(uint64_t)b->cover.st.st_size&&same_file(&name);close(fd);return same;
}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool one(vr_db_result *r){return vr_db_result_rows(r)==1U;}
static bool col(vr_db_result *r,size_t i,const char *s){const char *v=one(r)?vr_db_result_value(r,0,i,NULL):NULL;return v&&!strcmp(v,s);}
static bool marker(bridge *b,vr_db_transaction *tx,vr_db_result **r,vr_error *e){
#ifdef VR_BILI_PRODUCTION_WORKER
    return q(tx,"SELECT " VR_BILI_NATIVE_LEASE_SQL "$1::uuid)",1,&b->marker,r,e)&&col(*r,0,"t");
#else
    return q(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS(SELECT 1 FROM app_settings"
       " WHERE key='b137.synthetic.bili-worker' AND value_json=to_jsonb($1::text))",1,&b->marker,r,e)&&col(*r,0,"t");
#endif
}
static bool begin(bridge *b,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return alive(b)&&vr_db_transaction_begin(b->db,tx,e)&&q(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&
       q(*tx,"SET LOCAL lock_timeout='2s'",0,NULL,r,e)&&marker(b,*tx,r,e);
}
static bool cover_ready(void){
#if defined(VR_BILI_PRODUCTION_WORKER) || (defined(VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE) && VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE == 1)
    return vr_bili_wire_cover_ready_draft();
#else
    return false;
#endif
}
static bool optional_ready(bridge *b){
#if defined(VR_BILI_PRODUCTION_WORKER) || (defined(VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE) && VR_ENABLE_QUALIFIED_BILI_COVER_SUBTITLE_BRIDGE == 1)
    return b->optional_subtitle_admitted&&(b->marker_confirmed||vr_bili_subtitle_enqueue_ready_draft(b->marker));
#else
    (void)b;return false;
#endif
}
static bool current_tx(bridge *b,vr_db_transaction *tx,vr_db_result **r,vr_error *e){
    const char *p[]={b->item->task,b->item->workflow,b->item->job,b->item->lease_token,b->generation,b->original,
       b->configuration,b->metadata,b->marker,b->marker_confirmed?b->started:NULL};
    const char *env=getenv("VIDEOROLL_V2_BILIBILI_SUBTITLES");
    bool subtitle_off=env&&(!strcmp(env,"false")||!strcmp(env,"0"));
    bool ok=q(tx,"SELECT EXISTS(SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
      " JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=t.id JOIN publish_jobs p ON p.task_id=t.id"
      " JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text"
      " WHERE t.id=$1::uuid AND t.runtime_owner='rust' AND t.status='publishing' AND t.stopped_status IS NULL"
      " AND t.source_license::text<>'unknown' AND t.source_type::text<>'youtube'"
      " AND w.id=$2::uuid AND w.generation=$5::integer AND w.state='running' AND w.current_stage='publish'"
      " AND j.id=$3::uuid AND j.stage='publish' AND j.state='running' AND j.generation=$5::integer AND j.lease_token=$4::uuid"
      " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp()"
      " AND NOT w.configuration ? 'bilibili_auto_job_id' AND NOT w.configuration ? 'post_publish_p2'"
      " AND NOT COALESCE(w.configuration->'parallel_echo'='true'::jsonb,false) AND NOT COALESCE(w.configuration->'parallel_youdub'='true'::jsonb,false)"
      " AND j.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text AND j.attempts=1 AND j.max_attempts=1"
       " AND p.id=$6::uuid AND p.platform::text='bilibili' AND " VR_BILI_DIRECT_SCOPE " AND p.state='submitting' AND p.lease_owner='rust-v2' AND isfinite(p.lease_until)"
      " AND p.operation_key='publish-job:'||p.id::text AND p.account_id IS NOT DISTINCT FROM NULLIF(w.configuration->'bilibili_direct_v1'->>'account_id','')::uuid"
      " AND p.bili_account_id IS NOT DISTINCT FROM p.account_id AND p.finished_at IS NULL"
      " AND COALESCE(p.aid,'')='' AND COALESCE(p.bvid,'')='' AND COALESCE(p.external_id,'')='' AND COALESCE(p.external_url,'')=''"
      " AND p.lease_until>clock_timestamp() AND p.started_at IS NOT DISTINCT FROM $10::timestamptz"
      " AND i.runtime_engine='python' AND i.status='processing' AND i.lease_owner='rust-v2' AND i.completed_at IS NULL AND i.lease_token IS NULL"
      " AND isfinite(i.lease_until) AND i.lease_until>clock_timestamp()"
      " AND encode(sha256(convert_to((w.configuration->'bilibili_direct_v1')::text,'UTF8')),'hex')=$7::text"
       " AND encode(sha256(convert_to(p.meta_json::text,'UTF8')),'hex')=$8::text"
#ifdef VR_BILI_PRODUCTION_WORKER
       " AND j.lease_token::text=$9::text)"
#else
       ") AND EXISTS(SELECT 1 FROM app_settings WHERE key='b137.synthetic.bili-worker' AND value_json=to_jsonb($9::text))"
#endif
      " AND NOT COALESCE((SELECT value_json->'bilibili'='false'::jsonb FROM app_settings WHERE key='publish.platforms'),false)"
      " AND NOT COALESCE((SELECT value_json->'ai_activity_enabled'='true'::jsonb FROM app_settings WHERE key='bilibili.publish'),false)",
      10,p,r,e)&&col(*r,0,"t");
    return ok&&(subtitle_off||optional_ready(b)||(q(tx,"SELECT COALESCE((SELECT value_json->'subtitle_sync_enabled'='false'::jsonb FROM app_settings WHERE key='bilibili.publish'),false)"
      " OR COALESCE((SELECT value_json->'enabled'='false'::jsonb FROM app_settings WHERE key='bilibili.subtitle_sync.'||$1::text),false)",1,&b->item->job,r,e)&&col(*r,0,"t")));
}
static bool current(bridge *b,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=begin(b,&tx,&r,e)&&current_tx(b,tx,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool guard_hash(void *context,vr_error *e){return alive(context)?true:hold(e,"Bilibili descriptor digest interrupted");}
static bool asset(bridge *b,media *m,const char *kind,vr_error *e){
    bool is_cover=!strcmp(kind,"cover_image");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    const char *p[]={b->item->task,kind,m->key};
    if(!task_key(b->item->task,m->key)||!begin(b,&tx,&r,e)||!current_tx(b,tx,&r,e)||!q(tx,"SELECT COALESCE(o.checksum_sha256,lower(a.sha256)),COALESCE(o.size_bytes,a.size_bytes)::text FROM assets a"
       " LEFT JOIN storage_objects o ON o.storage_key=a.storage_key"
       " WHERE a.task_id=$1::uuid AND a.kind::text=$2::text AND a.storage_key=$3::text"
       " AND ((o.storage_key IS NULL AND a.sha256 IS NOT NULL AND a.size_bytes>0) OR (o.state='live'"
       " AND (a.sha256 IS NULL OR a.sha256='' OR lower(a.sha256)=o.checksum_sha256)"
       " AND (a.size_bytes IS NULL OR a.size_bytes=o.size_bytes)"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=o.storage_key AND r.owner_type='task' AND r.owner_id=a.task_id AND r.role=$2::text)))"
       " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a",3,p,&r,e)||!one(r))goto done;
    const char *sha=vr_db_result_value(r,0,0,NULL),*raw=vr_db_result_value(r,0,1,NULL);char *end=NULL;errno=0;
    if(!digest(sha)||!raw||!*raw)goto done;
    uintmax_t n=strtoumax(raw,&end,10);if(errno||!end||*end||!n||n>(is_cover?UINT64_C(8)*1024U*1024U:MAX_FILE))goto done;
    uint64_t opened=0,actual=0;char computed[65];m->fd=vr_storage_open_file(b->cfg->storage_root,m->key,&opened,e);
    if(m->fd<0||opened!=(uint64_t)n||fstat(m->fd,&m->st)!=0||!S_ISREG(m->st.st_mode)||m->st.st_size<=0||
       !vr_storage_fd_sha256_controlled(m->fd,computed,&actual,guard_hash,b,e)||actual!=opened||strcmp(sha,computed)||!same_file(m))goto done;
    memcpy(m->checksum,computed,65);ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    vr_video_probe probe={0};
    return ok&&(is_cover||(b->fixture?b->ops->video_probe(b->ops->context,m->fd,&m->st,b->cancel,e):
        vr_probe_video_controlled(b->cfg->ffprobe_binary,m->fd,&probe,guard_hash,b,e)))&&same_file(m)&&alive(b);
}
static bool dual_source(bridge *b,vr_error *e){
    if(b->count==1U)return true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool ok=begin(b,&tx,&r,e)&&current_tx(b,tx,&r,e)&&q(tx,
       "SELECT EXISTS(SELECT 1 FROM vr2_dubbing_runs d JOIN vr2_jobs j ON j.id=d.job_id"
       " WHERE d.task_id=$1::uuid AND d.output_video_key=$2::text AND d.source_video_key=(SELECT storage_key FROM assets"
       " WHERE task_id=$1::uuid AND kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1)"
       " AND d.source_srt_key=(SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1)"
       " AND d.model_status='succeeded' AND j.state='succeeded')",2,(const char *const[]){b->item->task,b->parts[1].key},&r,e)&&col(r,0,"t");
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool snapshot(bridge *b,const vr_bili_worker_view *v,vr_error *e){
    if(!copy(b->original,sizeof(b->original),v->original_publish_job)||!copy(b->account,sizeof(b->account),v->account?v->account:"")||
       !copy(b->fingerprint,sizeof(b->fingerprint),v->selected_cookie_fingerprint?v->selected_cookie_fingerprint:"")||
       !copy(b->configuration,sizeof(b->configuration),v->configuration_sha256)||!copy(b->metadata,sizeof(b->metadata),v->original_metadata_sha256)||
       !digest(b->configuration)||!digest(b->metadata)||(v->parts!=1U&&v->parts!=2U))return false;
    b->optional_subtitle_admitted=v->optional_subtitle_admitted;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;yyjson_doc *d=NULL;char *rawmeta=NULL;bool ok=false;
    if(!begin(b,&tx,&r,e)||!current_tx(b,tx,&r,e)||
       !q(tx,"SELECT configuration->'bilibili_direct_v1' FROM vr2_workflows WHERE id=$1::uuid AND octet_length(configuration::text)<=2097152"
       " AND configuration->'auto_publish_platforms'=jsonb_build_array('bilibili'::text)",1,&b->item->workflow,&r,e)||!one(r))goto done;
    size_t n=0;const char *raw=vr_db_result_value(r,0,0,&n);if(!raw||n>MAX_JSON||!(d=yyjson_read(raw,n,0)))goto done;
    yyjson_val *o=yyjson_doc_get_root(d),*parts=yyjson_obj_get(o,"parts"),*meta=yyjson_obj_get(o,"meta"),*cover=yyjson_obj_get(o,"cover_key");
    /* Optional explicit cover is now a separate qualified wire stage.
     * AI/predict/activity and Youtube collection remain held. */
    b->predict=eq(yyjson_obj_get(o,"typeid_mode"),"bilibili_predict");
    if((!b->predict&&!eq(yyjson_obj_get(o,"typeid_mode"),"meta"))||
       !yyjson_is_arr(parts)||yyjson_arr_size(parts)!=v->parts||!yyjson_is_obj(meta))goto done;
    if(cover&&!yyjson_is_null(cover)){
        const char *key=str(cover);
        if(!cover_ready()||!task_key(b->item->task,key)||!(b->cover.key=strdup(key)))goto done;
    }
    size_t m=0;rawmeta=yyjson_val_write(meta,0,&m);if(!rawmeta||vr_bili_prepared_meta(rawmeta,m,&b->meta,e)!=200)goto done;
    const char *fallback=str(yyjson_obj_get(meta,"title"));if(!fallback)goto done;
    b->count=v->parts;
    for(unsigned i=0;i<b->count;i++){
        yyjson_val *item=yyjson_arr_get(parts,i);const char *key=str(yyjson_obj_get(item,"key")),*title=str(yyjson_obj_get(item,"title"));
        if(!eq(yyjson_obj_get(item,"kind"),i?"video_dubbed":"video_final")||!task_key(b->item->task,key)||
           (i&&!strcmp(key,b->parts[0].key)))goto done;
        size_t start=0,trimmed=0;
        if(title&&!vr_management_trim_unicode_space(title,strlen(title),&start,&trimmed))goto done;
        const char *chosen=title&&trimmed?title:fallback;size_t length=strlen(chosen);
        if(length>1024U||!vr_management_trim_unicode_space(chosen,length,&start,&trimmed)||!trimmed)goto done;
        unsigned scalars=0;for(int32_t pos=0;pos<(int32_t)length;){UChar32 c;U8_NEXT((const uint8_t*)chosen,pos,(int32_t)length,c);if(c<0||++scalars>80U)goto done;}
        b->parts[i].key=strdup(key);b->parts[i].title=strdup(chosen);if(!b->parts[i].key||!b->parts[i].title)goto done;
    }
    if(!q(tx,"SELECT CASE WHEN jsonb_typeof(value_json->'upload_workers')='number' AND (value_json->>'upload_workers')~'^-?[0-9]+$'"
       " THEN LEAST(8,GREATEST(1,(value_json->>'upload_workers')::numeric))::text ELSE '4' END FROM app_settings WHERE key='bilibili.publish'",
       0,NULL,&r,e))goto done;
    b->worker_count=vr_db_result_rows(r)?(unsigned)strtoul(vr_db_result_value(r,0,0,NULL),NULL,10):4U;
    ok=b->worker_count>=1U&&b->worker_count<=8U;
done:
    free(rawmeta);yyjson_doc_free(d);vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}

static bool safe_material(const char *document,const char *cookie,size_t cn,const char *csrf,size_t sn){
    if(!document)return true;size_t n=strlen(document);
    if((cn&&memmem(document,n,cookie,cn))||(sn&&memmem(document,n,csrf,sn)))return false;
    /* Also reject actual long cookie components, not just the whole header.
     * Conservative on metadata containing a real selected credential. */
    size_t at=0;
    while(at<cn){size_t end=at;while(end<cn&&cookie[end]!=';')end++;
        const char *eq=memchr(cookie+at,'=',end-at);
        if(eq){const char *v=eq+1,*last=cookie+end;while(v<last&&(*v==' '||*v=='\t'))v++;
            while(last>v&&(last[-1]==' '||last[-1]=='\t'))last--;
            size_t k=(size_t)(last-v);if(k>=12U&&memmem(document,n,v,k))return false;}
        at=end+1U;
    }return true;
}
static bool safe_tree(yyjson_val *v,const char *cookie,size_t cn,const char *csrf,size_t sn,unsigned depth){
    if(depth>=127U)return false;
    if(yyjson_is_obj(v)){
        yyjson_val *key,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,key,item){
            const char *s=str(key);if(!s||!safe_material(s,cookie,cn,csrf,sn))return false;
            static const char *blocked[]={"cookie","cookie_enc","csrf","bili_jct","sessdata","secrets_encrypted","api_key","authorization","password","token","lease_token"};
            for(size_t j=0;j<sizeof(blocked)/sizeof(*blocked);j++)if(!strcasecmp(s,blocked[j]))return false;
            if(!safe_tree(item,cookie,cn,csrf,sn,depth+1U))return false;
        }
    }else if(yyjson_is_arr(v)){
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!safe_tree(item,cookie,cn,csrf,sn,depth+1U))return false;
    }else if(yyjson_is_str(v)){const char *s=str(v);if(!s||!safe_material(s,cookie,cn,csrf,sn))return false;}
    return true;
}
static bool safe_document(const char *doc,const char *cookie,size_t cn,const char *csrf,size_t sn){
    if(!doc)return true;yyjson_doc *d=yyjson_read(doc,strlen(doc),0);if(!d)return false;
    bool ok=safe_tree(yyjson_doc_get_root(d),cookie,cn,csrf,sn,0);yyjson_doc_free(d);return ok;
}
typedef struct {bridge *b;char *cookie,*csrf;size_t cookie_cap,csrf_cap;bool establish;} creds;
static bool credential_sink(void *context,const char *cookie,size_t cn,const char *csrf,size_t sn,const char binding[65],vr_error *e){
    creds *c=context;bridge *b=c->b;
    if(!cn||sn<12U||sn>80U)return false;
    for(size_t i=0;i<cn;i++)if((unsigned char)cookie[i]<32U||(unsigned char)cookie[i]==127U)return false;
    for(size_t i=0;i<sn;i++)if(!((csrf[i]>='0'&&csrf[i]<='9')||(csrf[i]>='a'&&csrf[i]<='z')||(csrf[i]>='A'&&csrf[i]<='Z')))return false;
    if(!alive(b)||!digest(binding)||!safe_document(b->meta,cookie,cn,csrf,sn)||!safe_document(b->payload,cookie,cn,csrf,sn)||
       !safe_document(b->receipt,cookie,cn,csrf,sn))return hold(e,"Bilibili typed publication data not credential-free");
    for(unsigned i=0;i<b->count;i++)if(!safe_material(b->parts[i].title,cookie,cn,csrf,sn)||
       !safe_material(b->parts[i].key,cookie,cn,csrf,sn))return false;
    if(c->establish){if(*b->binding)return false;memcpy(b->binding,binding,65);}
    else if(strcmp(binding,b->binding))return false;
    if(c->cookie||c->csrf){
        if(!c->cookie||!c->csrf||cn>=c->cookie_cap||sn>=c->csrf_cap||memchr(cookie,0,cn)||memchr(csrf,0,sn))return false;
        memcpy(c->cookie,cookie,cn);c->cookie[cn]=0;memcpy(c->csrf,csrf,sn);c->csrf[sn]=0;
    }return true;
}
static bool credential(bridge *b,bool establish,char *cookie,size_t cn,char *csrf,size_t sn,vr_error *e){
    creds x={b,cookie,csrf,cn,sn,establish};
    return vr_bili_worker_consume_credential(b->db,b->cfg,b->marker,*b->account?b->account:NULL,*b->fingerprint?b->fingerprint:NULL,
        establish?NULL:b->binding,credential_sink,&x,e)==200;
}
static bool same_snapshot(bridge *b,const vr_bili_worker_view *v){
    return v&&v->parts==b->count&&v->optional_subtitle_admitted==b->optional_subtitle_admitted&&!strcmp(v->task,b->item->task)&&!strcmp(v->workflow,b->item->workflow)&&
       !strcmp(v->stage_job,b->item->job)&&!strcmp(v->original_publish_job,b->original)&&
       !strcmp(v->account?v->account:"",b->account)&&!strcmp(v->selected_cookie_fingerprint?v->selected_cookie_fingerprint:"",b->fingerprint)&&
       !strcmp(v->configuration_sha256,b->configuration)&&!strcmp(v->original_metadata_sha256,b->metadata);
}
static bool active_asset_tx(bridge *b,vr_db_transaction *tx,vr_db_result **r,media *m,const char *kind,vr_error *e){
    char size[32];(void)snprintf(size,sizeof(size),"%" PRIu64,(uint64_t)m->st.st_size);
    const char *p[]={b->item->task,m->key,kind,m->checksum,size};
    return task_key(b->item->task,m->key)&&same_file(m)&&q(tx,"SELECT EXISTS(SELECT 1 FROM assets a LEFT JOIN storage_objects o ON o.storage_key=a.storage_key"
       " WHERE a.task_id=$1::uuid AND a.storage_key=$2::text AND a.kind::text=$3::text AND "
       " ((o.storage_key IS NULL AND lower(a.sha256)=$4::text AND a.size_bytes=$5::bigint) OR (o.state='live'"
       " AND o.checksum_sha256=$4::text AND o.size_bytes=$5::bigint"
       " AND (a.sha256 IS NULL OR a.sha256='' OR lower(a.sha256)=o.checksum_sha256)"
       " AND (a.size_bytes IS NULL OR a.size_bytes=o.size_bytes) AND EXISTS(SELECT 1 FROM storage_object_refs r"
       " WHERE r.storage_key=o.storage_key AND r.owner_type='task' AND r.owner_id=a.task_id AND r.role=$3::text))))",5,p,r,e)&&col(*r,0,"t");
}
static bool active_assets(bridge *b,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(b,&tx,&r,e)||!current_tx(b,tx,&r,e))goto done;
    for(unsigned i=0;i<b->count;i++)if(!active_asset_tx(b,tx,&r,&b->parts[i],i?"video_dubbed":"video_final",e))goto done;
    if(b->cover.key&&(!active_asset_tx(b,tx,&r,&b->cover,"cover_image",e)||!cover_named_current(b,e)))goto done;
    ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok&&dual_source(b,e);
}
static double interval_value(const char *stage,const char *field,double def,double low){
    char name[96];(void)snprintf(name,sizeof(name),"BILIBILI_PUBLISH_%s_%s_SECONDS",stage,field);
    const char *s=getenv(name);char *end=NULL;double value=def;
    if(s&&*s){errno=0;double x=strtod(s,&end);if(!errno&&end&&!*end&&isfinite(x))value=x;}
    return fmin(3600.0,fmax(low,value));
}
static bool gate(bridge *b,bool submit,vr_error *e){
    const char *key=submit?"runtime.bilibili.throttle.submit":"runtime.bilibili.throttle.upload",*stage=submit?"SUBMIT":"UPLOAD";
    while(alive(b)){
        vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool reserved=false,ok=false;double delay=0.0;
        if(!begin(b,&tx,&r,e)||!current_tx(b,tx,&r,e)||!q(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))",1,&key,&r,e))goto done;
        if(!q(tx,"SELECT extract(epoch FROM clock_timestamp())::double precision::text,"
           " COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'not_before')='number' THEN (value_json->>'not_before')::double precision END"
           " FROM app_settings WHERE key=$1),0)::text,(SELECT count(*) FROM tasks WHERE status='publishing')::text",1,&key,&r,e)||!one(r))goto done;
        const char *a=vr_db_result_value(r,0,0,NULL),*n=vr_db_result_value(r,0,1,NULL),*p=vr_db_result_value(r,0,2,NULL);
        if(!a||!n||!p)goto done;
        double now=strtod(a,NULL),next=strtod(n,NULL);int64_t pending=strtoll(p,NULL,10);
        if(!isfinite(now)||!isfinite(next)||pending<0)goto done;
        delay=next-now;
        if(delay<=0.0){
            double base=interval_value(stage,"BASE",submit?20.0:45.0,1.0),step=interval_value(stage,"QUEUE_STEP",submit?8.0:15.0,0.0);
            double cap=interval_value(stage,"MAX",submit?90.0:180.0,1.0),gap=fmin(cap,base+(double)(pending>0?pending-1:0)*step);
            char time[64];(void)snprintf(time,sizeof(time),"%.17g",now+gap);
            unsigned long changed=0;if(!alive(b)||!q(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,jsonb_build_object('not_before',$2::double precision),1)"
               " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",
               2,(const char *const[]){key,time},&r,e)||!vr_db_result_affected_rows(r,&changed)||changed!=1U||!marker(b,tx,&r,e))goto done;
            reserved=vr_db_transaction_commit(tx,e);tx=NULL;ok=reserved;
        }else ok=true;
done:
        vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
        if(!ok)return false;
        if(reserved)return current(b,e);
        int64_t monotonic_now=milliseconds();int64_t sleep_ms=(int64_t)(fmin(2.0,fmax(0.05,delay))*1000.0);
        if(monotonic_now<0||monotonic_now+sleep_ms>=b->deadline)return false;
        struct timespec t={sleep_ms/1000,(long)(sleep_ms%1000)*1000000L};
        if(nanosleep(&t,NULL)!=0&&errno!=EINTR)return false;
    }return false;
}
static bool authorize_wire(void *,vr_bili_wire_stage,const struct stat *,const char *,size_t,const atomic_bool *,vr_error *);
static bool credential_wire(void *,char *,size_t,char *,size_t,const atomic_bool *,vr_error *);
static int review(bridge *b,const char *meta,vr_error *e){
    return b->fixture?vr_publish_review_ensure_approved(b->db,b->cfg->storage_root,b->item->task,meta,b->cancel,NULL,NULL,e):
        vr_publish_review_ensure_approved_v1(b->db,b->cfg->storage_root,b->item->task,meta,b->cancel,e);
}
static bool verify_activity(bridge *b,vr_error *e){
    vr_bili_wire_operator op={.authorize=authorize_wire,.credential=credential_wire,.context=b};
    b->activity_active=true;
    bool ok=vr_bili_wire_verify_activity(&op,b->meta,strlen(b->meta),b->cancel,e);
    b->activity_active=false;return ok;
}
static bool preflight(void *context,const vr_bili_worker_view *v,char binding[65],const atomic_bool *cancel,vr_error *e){
    bridge *b=context;(void)cancel;
    if(!snapshot(b,v,e)||!same_snapshot(b,v)||!credential(b,true,NULL,0,NULL,0,e)||!dual_source(b,e))return false;
    for(unsigned i=0;i<b->count;i++){
        if(!asset(b,&b->parts[i],i?"video_dubbed":"video_final",e))return false;
        uint64_t n=(uint64_t)b->parts[i].st.st_size;if(b->total>UINT64_MAX-n)return false;b->total+=n;
    }
    if(b->cover.key&&(!cover_ready()||!asset(b,&b->cover,"cover_image",e)||!cover_named_current(b,e)))return false;
    /* Existing exact force=false review, no fake provider result. NULL
     * adapter permits only independently qualified disabled/cached approval. */
    if(review(b,b->meta,e)!=200||
       !(b->fixture?b->ops->creator_verify(b->ops->context,v,b->binding,b->meta,b->cancel,e):verify_activity(b,e))||!active_assets(b,e)||
       !credential(b,false,NULL,0,NULL,0,e)||!gate(b,false,e))return false;
    b->upload_gate=true;memcpy(binding,b->binding,65);return true;
}
static bool started(bridge *b,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(b,&tx,&r,e)||!q(tx,"SELECT started_at::text FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid"
       " AND state='submitting' AND lease_owner='rust-v2' AND started_at IS NOT NULL AND isfinite(started_at)",
       2,(const char *const[]){b->original,b->item->task},&r,e)||!one(r))goto done;
    if(!copy(b->started,sizeof(b->started),vr_db_result_value(r,0,0,NULL)))goto done;
    b->marker_confirmed=true;ok=current_tx(b,tx,&r,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool authorize_wire(void *context,vr_bili_wire_stage stage,const struct stat *file,const char *doc,size_t n,
    const atomic_bool *cancel,vr_error *e){
    bridge *b=context;(void)cancel;
    if(stage==VR_BILI_WIRE_ACTIVITY)return !b->fixture&&b->activity_active&&alive(b)&&doc&&n==strlen(b->meta)&&
        !memcmp(doc,b->meta,n)&&active_assets(b,e)&&credential(b,false,NULL,0,NULL,0,e);
    if(!b->marker_confirmed||!alive(b)||!active_assets(b,e)||!credential(b,false,NULL,0,NULL,0,e))return false;
    if(stage==VR_BILI_WIRE_PREDICT)return b->predict&&b->index==b->count&&b->before==b->total&&!b->submit_gate;
    if(stage==VR_BILI_WIRE_CREATE)return b->submit_gate&&(!b->cover.key||b->cover_done)&&b->payload&&doc&&strlen(b->payload)==n&&!memcmp(doc,b->payload,n);
    if(stage==VR_BILI_WIRE_COVER){
        const struct stat *st=&b->cover.st;
        return cover_ready()&&b->cover.key&&b->cover_attempted&&b->cover_wire_active&&!b->cover_done&&b->upload_gate&&
           !b->submit_gate&&b->index==0&&file&&!doc&&!n&&file->st_dev==st->st_dev&&file->st_ino==st->st_ino&&
           file->st_size==st->st_size&&file->st_mtim.tv_sec==st->st_mtim.tv_sec&&file->st_mtim.tv_nsec==st->st_mtim.tv_nsec&&
           file->st_ctim.tv_sec==st->st_ctim.tv_sec&&file->st_ctim.tv_nsec==st->st_ctim.tv_nsec&&same_file(&b->cover);
    }
    if(stage==VR_BILI_WIRE_OWNER||stage==VR_BILI_WIRE_EDIT||!b->upload_gate||(b->cover.key&&!b->cover_done)||b->index>=b->count||!file)return false;
    const struct stat *st=&b->parts[b->index].st;
    return file->st_dev==st->st_dev&&file->st_ino==st->st_ino&&file->st_size==st->st_size;
}
static bool credential_wire(void *context,char *cookie,size_t cn,char *csrf,size_t sn,const atomic_bool *cancel,vr_error *e){
    (void)cancel;bridge *b=context;return (b->marker_confirmed||(!b->fixture&&b->activity_active))&&current(b,e)&&credential(b,false,cookie,cn,csrf,sn,e);
}
static bool progress_wire(void *context,uint64_t done,bool active,const atomic_bool *cancel,vr_error *e){
    (void)cancel;bridge *b=context;
    return b->index<b->count&&done<=(uint64_t)b->parts[b->index].st.st_size&&alive(b)&&
        vr_bili_worker_progress_draft(b->db,b->marker,b->proof,b->before,done,b->total,active,b->cancel,e);
}
static bool put(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *value){
    if(!value||yyjson_is_null(value))return true;
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key),*v=yyjson_val_mut_copy(d,value);
    return k&&v&&yyjson_mut_obj_put(o,k,v);
}
static bool apply_cover(bridge *b,const char *url,vr_error *e){
    if(!b->cover.key||!b->cover_attempted||b->cover_done||!url||strncmp(url,"https://",8)||strlen(url)>2048U||
       !same_file(&b->cover)||!active_assets(b,e)||!credential(b,false,NULL,0,NULL,0,e))return false;
    yyjson_doc *original=yyjson_read(b->meta,strlen(b->meta),0);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);char *raw=NULL,*next=NULL;bool ok=false;
    yyjson_mut_val *root=original&&out?yyjson_val_mut_copy(out,yyjson_doc_get_root(original)):NULL;
    yyjson_mut_val *key=out?yyjson_mut_strcpy(out,"cover"):NULL,*value=out?yyjson_mut_strcpy(out,url):NULL;
    if(!root||!key||!value||!yyjson_mut_obj_put(root,key,value))goto done;
    yyjson_mut_doc_set_root(out,root);size_t length=0;raw=yyjson_mut_write(out,0,&length);
    if(!raw||length>MAX_JSON||vr_bili_prepared_meta(raw,length,&next,e)!=200||!next)goto done;
    yyjson_doc *validated=yyjson_read(next,strlen(next),0);
    yyjson_val *before=yyjson_doc_get_root(original),*after=validated?yyjson_doc_get_root(validated):NULL;
    bool matching=yyjson_is_obj(before)&&yyjson_is_obj(after)&&eq(yyjson_obj_get(after,"cover"),url);
    size_t i,n;yyjson_val *field,*v;
    if(matching)yyjson_obj_foreach(before,i,n,field,v){
        const char *name=str(field);if(!name|| (strcmp(name,"cover")&&!yyjson_equals(v,yyjson_obj_get(after,name)))){matching=false;break;}
    }
    if(matching)yyjson_obj_foreach(after,i,n,field,v){
        const char *name=str(field);if(!name||(strcmp(name,"cover")&&!yyjson_equals(v,yyjson_obj_get(before,name)))){matching=false;break;}
    }
    yyjson_doc_free(validated);if(!matching)goto done;
    free(b->meta);b->meta=next;next=NULL;
    /* Actual returned verified URL only; later payload+receipt are built
     * from this final typed metadata, not the pre-upload draft. */
    b->cover_done=credential(b,false,NULL,0,NULL,0,e);ok=b->cover_done;
done:free(raw);free(next);yyjson_mut_doc_free(out);yyjson_doc_free(original);return ok;
}
static bool select_type(bridge *b,const vr_bili_wire_operator *op,vr_error *e){
    yyjson_doc *d=yyjson_read(b->meta,strlen(b->meta),0);
    yyjson_mut_doc *out=NULL;char *raw=NULL,*next=NULL;bool ok=false;
    if(!d)goto done;
    yyjson_val *meta=yyjson_doc_get_root(d);
    b->original_type=(uint32_t)yyjson_get_uint(yyjson_obj_get(meta,"typeid"));if(!b->original_type)goto done;
    vr_error optional={0};
    if(!b->predict||!vr_bili_wire_predict(op,&b->parts[0].uploaded,str(yyjson_obj_get(meta,"title")),b->cancel,&b->predicted,&optional)){
        ok=true;goto done;
    }
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *root=yyjson_val_mut_copy(out,meta),*key=yyjson_mut_str(out,"typeid"),*value=yyjson_mut_uint(out,b->predicted);
    if(!root||!key||!value||!yyjson_mut_obj_put(root,key,value))goto done;
    yyjson_mut_doc_set_root(out,root);size_t n=0;raw=yyjson_mut_write(out,0,&n);
    if(!raw||vr_bili_prepared_meta(raw,n,&next,e)!=200)goto done;
    free(b->meta);b->meta=next;next=NULL;ok=true;
done:
    free(raw);free(next);yyjson_mut_doc_free(out);yyjson_doc_free(d);return ok;
}
static bool payload(bridge *b,vr_error *e){
    if(b->cover.key&&!b->cover_done)return false;
    yyjson_doc *d=yyjson_read(b->meta,strlen(b->meta),0);yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);bool ok=false;
    if(!d||!out)goto done;
    yyjson_val *m=yyjson_doc_get_root(d),*tags=yyjson_obj_get(m,"tags"),*cover=yyjson_obj_get(m,"cover"),*copyright=yyjson_obj_get(m,"copyright");
    yyjson_mut_val *o=yyjson_mut_obj(out),*videos=yyjson_mut_arr(out),*subtitle=yyjson_mut_obj(out);
    char joined[4096]={0};size_t used=0;
    yyjson_val *tag;size_t i,n;yyjson_arr_foreach(tags,i,n,tag){
        const char *s=str(tag);if(!s||strlen(s)+2U>sizeof(joined)-used)goto done;
        if(i)joined[used++]=',';memcpy(joined+used,s,strlen(s));used+=strlen(s);
    }
    if(!o||!videos||!subtitle||!yyjson_mut_obj_add_sint(out,subtitle,"open",0)||!yyjson_mut_obj_add_str(out,subtitle,"lan","")||
       !yyjson_mut_obj_add_val(out,o,"videos",videos)||!yyjson_mut_obj_add_val(out,o,"subtitle",subtitle))goto done;
    for(unsigned j=0;j<b->count;j++){
        media *p=&b->parts[j];yyjson_mut_val *v=yyjson_mut_obj(out);
        if(!v||p->uploaded.cid<=0||!*p->uploaded.filename||!yyjson_mut_obj_add_strcpy(out,v,"filename",p->uploaded.filename)||
           !yyjson_mut_obj_add_strcpy(out,v,"title",p->title)||!yyjson_mut_obj_add_str(out,v,"desc","")||
           !yyjson_mut_obj_add_sint(out,v,"cid",p->uploaded.cid)||!yyjson_mut_arr_append(videos,v))goto done;
    }
    if(!put(out,o,"title",yyjson_obj_get(m,"title"))||!put(out,o,"copyright",copyright)||!put(out,o,"tid",yyjson_obj_get(m,"typeid"))||
       !put(out,o,"desc",yyjson_obj_get(m,"desc"))||!put(out,o,"topic_id",yyjson_obj_get(m,"topic_id"))||
       !put(out,o,"mission_id",yyjson_obj_get(m,"mission_id"))||!yyjson_mut_obj_add_strcpy(out,o,"tag",joined)||
       !yyjson_mut_obj_add_str(out,o,"cover43","")||!yyjson_mut_obj_add_str(out,o,"dynamic",""))goto done;
    if(str(cover)&&*str(cover)&&!put(out,o,"cover",cover))goto done;
    if(yyjson_get_int(copyright)==2&&!put(out,o,"source",yyjson_obj_get(m,"source")))goto done;
    static const struct{const char *key;int value;} fields[]={{"desc_format_id",9999},{"recreate",-1},{"interactive",0},
       {"act_reserve_create",0},{"no_disturbance",0},{"no_reprint",1},{"dolby",0},{"lossless_music",0},{"web_os",3}};
    for(size_t j=0;j<sizeof(fields)/sizeof(*fields);j++)if(!yyjson_mut_obj_add_sint(out,o,fields[j].key,fields[j].value))goto done;
    yyjson_val *k,*value;yyjson_obj_foreach(m,i,n,k,value){
        const char *key=str(k);if(!key)goto done;
        static const char *base[]={"title","desc","typeid","tags","copyright","source","cover","topic_id","mission_id","activity_name"};
        bool skip=false;for(size_t j=0;j<sizeof(base)/sizeof(*base);j++)if(!strcmp(key,base[j]))skip=true;
        if(!skip&&!put(out,o,!strcmp(key,"up_close_danmaku")?"up_close_danmu":key,value))goto done;
    }
    yyjson_mut_doc_set_root(out,o);size_t length=0;b->payload=yyjson_mut_write(out,0,&length);
    ok=b->payload&&length<=MAX_JSON&&credential(b,false,NULL,0,NULL,0,e);
done:yyjson_doc_free(d);yyjson_mut_doc_free(out);return ok;
}
static bool downgrade_description(bridge *b,vr_error *e){
    yyjson_doc *d=yyjson_read(b->meta,strlen(b->meta),0);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);char *shorter=NULL,*raw=NULL,*next=NULL;bool ok=false;
    if(!d||!out)goto done;
    yyjson_val *meta=yyjson_doc_get_root(d),*extra=yyjson_obj_get(meta,"desc_v2");
    const char *desc=str(yyjson_obj_get(meta,"desc"));size_t start=0,n=0;
    if(!desc||!vr_management_trim_unicode_space(desc,strlen(desc),&start,&n)||n>INT32_MAX)goto done;
    int32_t i=0,take=0;unsigned units=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t *)desc+start,i,(int32_t)n,cp);if(cp<0)goto done;
        units+=cp<128?1U:2U;if(units<=1598U)take=i;}
    if(units<=1600U&&(!extra||yyjson_is_null(extra)))goto done;
    yyjson_mut_val *root=yyjson_val_mut_copy(out,meta);if(!root)goto done;
    if(units>1600U){
        size_t left=0,len=0;
        if(!vr_management_trim_unicode_space(desc+start,(size_t)take,&left,&len))goto done;
        shorter=malloc(len+4U);if(!shorter)goto done;
        memcpy(shorter,desc+start+left,len);memcpy(shorter+len,"…",4U);
        yyjson_mut_val *key=yyjson_mut_str(out,"desc"),*value=yyjson_mut_strcpy(out,shorter);
        if(!key||!value||!yyjson_mut_obj_put(root,key,value))goto done;
    }
    (void)yyjson_mut_obj_remove_key(root,"desc_v2");
    yyjson_mut_doc_set_root(out,root);size_t length=0;
    raw=yyjson_mut_write(out,0,&length);
    if(!raw||vr_bili_prepared_meta(raw,length,&next,e)!=200||review(b,next,e)!=200)goto done;
    free(b->meta);b->meta=next;next=NULL;free(b->payload);b->payload=NULL;
    ok=payload(b,e)&&gate(b,true,e);
done:
    free(shorter);free(raw);free(next);yyjson_mut_doc_free(out);yyjson_doc_free(d);return ok;
}
static bool receipt(bridge *b,const char *wire,vr_error *e){
    yyjson_doc *d=yyjson_read(wire,strlen(wire),0),*m=yyjson_read(b->meta,strlen(b->meta),0);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);bool ok=false;
    if(!d||!m||!out)goto done;
    yyjson_val *actual=yyjson_doc_get_root(d),*aid=yyjson_obj_get(actual,"aid"),*parts=yyjson_obj_get(actual,"parts");
    const char *bv=str(yyjson_obj_get(actual,"bvid")),*external=str(yyjson_obj_get(actual,"external_id"));
    if(!yyjson_is_obj(actual)||yyjson_obj_size(actual)!=6U||!yyjson_is_true(yyjson_obj_get(actual,"confirmed"))||
       !yyjson_is_true(yyjson_obj_get(actual,"native_bilibili"))||!bv||!external||strcmp(bv,external)||strncmp(bv,"BV",2)||strlen(bv)>32U||
       !yyjson_is_uint(parts)||yyjson_get_uint(parts)!=b->count||!aid||(!yyjson_is_null(aid)&&(!yyjson_is_int(aid)||(yyjson_is_uint(aid)?(yyjson_get_uint(aid)==0||yyjson_get_uint(aid)>(uint64_t)INT64_MAX):yyjson_get_sint(aid)<=0))))goto done;
    yyjson_mut_val *core=yyjson_mut_obj(out);
    if(!core||!yyjson_mut_obj_add_bool(out,core,"confirmed",true)||!yyjson_mut_obj_add_bool(out,core,"native_bilibili",true)||
       !yyjson_mut_obj_add_strcpy(out,core,"bvid",bv)||!yyjson_mut_obj_add_strcpy(out,core,"external_id",bv)||
       !yyjson_mut_obj_add_uint(out,core,"parts",b->count)||!yyjson_mut_obj_add_val(out,core,"aid",yyjson_val_mut_copy(out,aid)))goto done;
    yyjson_mut_doc_set_root(out,core);
    yyjson_val *meta=yyjson_doc_get_root(m),*topic=yyjson_obj_get(meta,"topic_id"),*mission=yyjson_obj_get(meta,"mission_id"),*tags=yyjson_obj_get(meta,"tags");
    yyjson_mut_val *root=yyjson_mut_doc_get_root(out),*binding=yyjson_mut_obj(out),*type=yyjson_mut_obj(out),*activity=yyjson_mut_obj(out),*tag=yyjson_mut_obj(out),*ai=yyjson_mut_obj(out);
    if(!root||!binding||!type||!activity||!tag||!ai||
       !(*b->account?yyjson_mut_obj_add_strcpy(out,binding,"account_id",b->account):yyjson_mut_obj_add_null(out,binding,"account_id"))||
       !yyjson_mut_obj_add_strcpy(out,binding,"credential_sha256",b->binding)||
       !yyjson_mut_obj_add_str(out,type,"mode",b->predict?"bilibili_predict":"meta")||
       !yyjson_mut_obj_add_str(out,type,"selected_by",b->predicted?"bilibili_predict":"meta")||
       !yyjson_mut_obj_add_val(out,type,"selected",yyjson_val_mut_copy(out,yyjson_obj_get(meta,"typeid")))||
       !yyjson_mut_obj_add_uint(out,type,"meta",b->original_type)||
       !(b->predicted?yyjson_mut_obj_add_uint(out,type,"predicted",b->predicted):yyjson_mut_obj_add_null(out,type,"predicted"))||
       !yyjson_mut_obj_add_bool(out,ai,"ok",false)||!yyjson_mut_obj_add_val(out,type,"ai",ai)||
       !yyjson_mut_obj_add_bool(out,activity,"enabled",false)||!yyjson_mut_obj_add_bool(out,activity,"selected",false)||
       !yyjson_mut_obj_add_str(out,activity,"reason",(topic&&!yyjson_is_null(topic))||(mission&&!yyjson_is_null(mission))?"manual_preserved":"disabled")||
       !(topic?yyjson_mut_obj_add_val(out,activity,"submitted_topic_id",yyjson_val_mut_copy(out,topic)):yyjson_mut_obj_add_null(out,activity,"submitted_topic_id"))||
       !(mission?yyjson_mut_obj_add_val(out,activity,"submitted_mission_id",yyjson_val_mut_copy(out,mission)):yyjson_mut_obj_add_null(out,activity,"submitted_mission_id"))||
       !yyjson_mut_obj_add_val(out,activity,"submitted_tags",yyjson_val_mut_copy(out,tags))||
       !yyjson_mut_obj_add_str(out,tag,"source","manual_or_saved")||!yyjson_mut_obj_add_val(out,tag,"tags",yyjson_val_mut_copy(out,tags))||
       !yyjson_mut_obj_add_val(out,root,"submitted_meta",yyjson_val_mut_copy(out,meta))||!yyjson_mut_obj_add_val(out,root,"typeid",type)||
       !yyjson_mut_obj_add_val(out,root,"activity",activity)||!yyjson_mut_obj_add_val(out,root,"tag_analysis",tag)||
       !yyjson_mut_obj_add_val(out,root,"publication_binding",binding))goto done;
    b->receipt=yyjson_mut_write(out,0,&b->receipt_length);
    ok=b->receipt&&b->receipt_length<=MAX_JSON&&credential(b,false,NULL,0,NULL,0,e);
done:yyjson_doc_free(d);yyjson_doc_free(m);yyjson_mut_doc_free(out);return ok;
}
static bool observe(void *context,const vr_bili_worker_view *view,const char *started_at,vr_bili_worker_observation *out,
    const atomic_bool *cancel,vr_error *e){
    bridge *b=context;(void)cancel;
    if(!b->terminal||b->observer_used||!same_snapshot(b,view)||strcmp(started_at,b->started)||!b->marker_confirmed||!alive(b))
        return hold(e,"Bilibili exact terminal observation not qualified");
    b->observer_used=true;memset(out,0,sizeof(*out));
    if(b->confirmed){out->outcome=VR_BILI_OBS_CONFIRMED;out->receipt_json=b->receipt;out->receipt_length=b->receipt_length;b->receipt=NULL;b->receipt_length=0;}
    else{out->outcome=b->rejected?VR_BILI_OBS_REJECTED:VR_BILI_OBS_UNCERTAIN;out->safe_error=b->safe_error;}
    return true;
}
static vr_bili_worker_bridge_result execute(vr_db_pool *db,const vr_config *cfg,const char *marker_id,
    const vr_bili_worker_item *item,const vr_bili_worker_wire_prerequisites *ops,const atomic_bool *cancel,bool fixture,vr_error *e){
    if((!fixture&&!enabled())||!db||!cfg||!cfg->native_bilibili_allowed||!cfg->storage_root||!*cfg->storage_root||!marker_id||!item||
       (fixture?(!ops||!ops->creator_verify||!ops->video_probe):(ops||!cfg->ffprobe_binary))||
       (cfg->native_bilibili_api_base&&strcmp(cfg->native_bilibili_api_base,"https://member.bilibili.com")&&
       strcmp(cfg->native_bilibili_api_base,"https://member.bilibili.com/"))){hold(e,"Bilibili direct Worker wire bridge not qualified");return VR_BILI_BRIDGE_HELD;}
    bridge b={.db=db,.cfg=cfg,.marker=marker_id,.item=item,.ops=ops,.cancel=cancel,.fixture=fixture,.parts={{.fd=-1},{.fd=-1}},.cover={.fd=-1}};
    int64_t now=milliseconds();if(now<0||now>INT64_MAX-14400000)return VR_BILI_BRIDGE_HELD;b.deadline=now+14400000;
    (void)snprintf(b.generation,sizeof(b.generation),"%" PRId32,item->generation);
    bool ok=false,marker_attempted=false;char *wire=NULL,*cover_url=NULL;
    if(!vr_bili_worker_capture_draft(db,marker_id,item,cancel,&b.proof,e))goto done;
    marker_attempted=true;
    if(!vr_bili_worker_mark_started_draft(db,marker_id,b.proof,preflight,&b,cancel,e)){
        if(!fixture&&vr_bili_worker_fail_before_start(db,marker_id,b.proof,cancel,e)){b.rejected=true;ok=true;}
        goto done;
    }
    if(!started(&b,e))goto done;
    vr_bili_wire_operator wire_op={authorize_wire,credential_wire,progress_wire,&b};
    b.safe_error="Bilibili upload or submission outcome uncertain; verify platform before retry";
    if(b.cover.key){
        if(!cover_ready()||b.cover_attempted)goto settle;
        b.cover_attempted=true;b.cover_wire_active=true;
        vr_bili_wire_outcome result=vr_bili_wire_cover_draft(&wire_op,b.cover.fd,&b.cover.st,cancel,&cover_url,e);
        b.cover_wire_active=false;
        if(result!=VR_BILI_WIRE_OK||!cover_url||!apply_cover(&b,cover_url,e))goto settle;
        free(cover_url);cover_url=NULL;
    }
    for(b.index=0;b.index<b.count;b.index++){
        media *m=&b.parts[b.index];const char *leaf=strrchr(m->key,'/');
        if(!leaf||!leaf[1]||vr_bili_wire_upload_draft(&wire_op,m->fd,&m->st,leaf+1,b.worker_count,cancel,&m->uploaded,e)!=VR_BILI_WIRE_OK)goto settle;
        b.before+=(uint64_t)m->st.st_size;
    }
    if(b.before!=b.total||!vr_bili_worker_progress_draft(db,marker_id,b.proof,0,b.before,b.total,false,cancel,e)||
       !select_type(&b,&wire_op,e)||!payload(&b,e)||!gate(&b,true,e))goto settle;
    b.submit_gate=true;
    if(!fixture&&!verify_activity(&b,e)){
        b.rejected=true;b.safe_error="Bilibili activity could not be reverified; no archive was submitted";goto settle;
    }
    vr_bili_wire_outcome outcome=vr_bili_wire_create_draft(&wire_op,b.payload,strlen(b.payload),cancel,&wire,e);
    if(outcome==VR_BILI_WIRE_DESC_REJECTED&&downgrade_description(&b,e))
        outcome=vr_bili_wire_create_draft(&wire_op,b.payload,strlen(b.payload),cancel,&wire,e);
    if(outcome==VR_BILI_WIRE_OK&&wire&&receipt(&b,wire,e))b.confirmed=true;
    else if(outcome==VR_BILI_WIRE_REJECTED||outcome==VR_BILI_WIRE_DESC_REJECTED||outcome==VR_BILI_WIRE_RATE_LIMITED){
        b.rejected=true;b.safe_error=outcome==VR_BILI_WIRE_RATE_LIMITED?"Bilibili rejected submission due to rate limit":
            "Bilibili explicitly rejected archive submission";
    }
settle:
    b.terminal=true;
    ok=vr_bili_worker_finish_draft(db,marker_id,b.proof,observe,&b,cancel,e);
done:
    free(cover_url);free(wire);free(b.meta);free(b.payload);free(b.receipt);
    if(b.cover.fd>=0)close(b.cover.fd);free(b.cover.key);free(b.cover.title);
    for(unsigned i=0;i<2;i++){if(b.parts[i].fd>=0)close(b.parts[i].fd);free(b.parts[i].key);free(b.parts[i].title);}
    bool confirmed=b.confirmed,rejected=b.rejected;
    vr_bili_worker_proof_free(b.proof);vr_crypto_clear(&b,sizeof(b));
    if(ok)return confirmed?VR_BILI_BRIDGE_CONFIRMED_SETTLED:rejected?VR_BILI_BRIDGE_REJECTED_SETTLED:VR_BILI_BRIDGE_UNKNOWN_SETTLED;
    hold(e,"Bilibili direct Worker path held or outcome uncertain; reconcile, never replay");
    return marker_attempted?VR_BILI_BRIDGE_UNKNOWN_RETAINED:VR_BILI_BRIDGE_HELD;
}

vr_bili_worker_bridge_result vr_bili_worker_wire_bridge_draft(vr_db_pool *db,const vr_config *cfg,const char *marker,
    const vr_bili_worker_item *item,const vr_bili_worker_wire_prerequisites *ops,const atomic_bool *cancel,vr_error *e){
    return execute(db,cfg,marker,item,ops,cancel,false,e);
}

#if defined(VR_TEST_ONLY_PUBLISH_BILI_NATIVE) && VR_TEST_ONLY_PUBLISH_BILI_NATIVE == 1
/* Test link exclusively. Do not export this entry from ordinary builds.
 * Still requires the observed worker namespace and DB fencing checks. */
extern bool vr_bili_native_fixture_no_network(void);
vr_bili_worker_bridge_result vr_bili_worker_wire_bridge_fixture(vr_db_pool *db,const vr_config *cfg,const char *marker,
    const vr_bili_worker_item *item,const vr_bili_worker_wire_prerequisites *ops,const atomic_bool *cancel,vr_error *e){
    if(!vr_bili_native_fixture_no_network())return VR_BILI_BRIDGE_HELD;
    return execute(db,cfg,marker,item,ops,cancel,true,e);
}
#endif
