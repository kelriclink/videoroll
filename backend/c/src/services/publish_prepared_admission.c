#define _POSIX_C_SOURCE 200809L
#include "social_publish_v1.h"
#include "bilibili_direct_private.h"
#include "videoroll/publish_prepared_admission.h"
#include "videoroll/publish_all_guard.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/storage.h"
#include <yyjson.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define JSON_MAX (2U*1024U*1024U)
#define META_MAX (64U*1024U)
#define OPTIONS_MAX (16U*1024U)
#define HISTORY_MAX 1024U
#define KEY_MAX 1024U

static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
        status==409?VR_ERROR_CONFLICT:status==501||status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool cmd(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool row,vr_error *e){
    vr_db_result *r=NULL;unsigned long affected=0;
    bool ok=q(tx,sql,n,p,&r,e)&&(!row||(vr_db_result_affected_rows(r,&affected)&&affected==1));
    vr_db_result_free(r);return ok;
}
static bool col(vr_db_result *r,size_t row,size_t i,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,row,i,&n);
    return v&&strlen(s)==n&&!memcmp(v,s,n);
}
static bool predicate(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool *v,vr_error *e){
    vr_db_result *r=NULL;bool ok=q(tx,sql,n,p,&r,e)&&vr_db_result_rows(r)==1&&(col(r,0,0,"t")||col(r,0,0,"f"));
    if(ok)*v=col(r,0,0,"t");vr_db_result_free(r);return ok;
}
static bool uuid4(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    int n=snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    vr_crypto_clear(b,sizeof(b));return n==36;
}
static bool uuid(const char *s){
    unsigned char b[16];char canonical[37];
    if(!s||strlen(s)!=36||!vr_agent_uuid_parse(s,36,b))return false;
    int n=snprintf(canonical,sizeof(canonical),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    return n==36&&!strcmp(s,canonical);
}
static bool fp(const char *s){
    if(!s||strlen(s)!=64)return false;
    for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool platform(const char *s,bool social){
    return s&&((!social&&!strcmp(s,"bilibili"))||!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));
}
static bool equal_optional(const char *a,const char *b){return a&&b?!strcmp(a,b):a==b;}
static bool active(const atomic_bool *cancel,vr_error *e){
    if(cancel&&atomic_load(cancel)){fail(e,503,"publication admission interrupted");return false;}
    return true;
}
static bool hash_active(void *opaque,vr_error *e){return active((const atomic_bool *)opaque,e);}
static yyjson_doc *document(const char *s,size_t limit){
    if(!s||strlen(s)>limit)return NULL;
    return yyjson_read(s,strlen(s),0);
}
static bool object(const char *s,size_t limit,bool nonempty){
    yyjson_doc *d=document(s,limit);
    bool ok=d&&yyjson_is_obj(yyjson_doc_get_root(d))&&(!nonempty||yyjson_obj_size(yyjson_doc_get_root(d)));
    yyjson_doc_free(d);return ok;
}
static bool key_valid(const char *key){
    return key&&strlen(key)<=KEY_MAX&&vr_storage_key_valid(key,strlen(key));
}
/* Literal original storage::task_asset_key semantics: known native foreign
 * owner is refused, unknown native category/owner remains native and must
 * still satisfy exact scoped asset evidence. Legacy requires leaf+owner. */
bool vr_publish_task_media_key(const char *task,const char *key){
    static const char *const native[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    static const char *const legacy[]={"raw","final","sub","work","log","meta","dub"};
    if(!key_valid(key)||!uuid(task))return false;
    bool v2=!strncmp(key,"v2/",3U);const char *s=key+(v2?3U:0U),*slash=strchr(s,'/');
    if(!slash)return v2;
    const char *const *dirs=v2?native:legacy;size_t n=v2?sizeof(native)/sizeof(*native):sizeof(legacy)/sizeof(*legacy);
    bool found=false;for(size_t i=0;i<n;i++)if(strlen(dirs[i])==(size_t)(slash-s)&&!memcmp(dirs[i],s,(size_t)(slash-s))){found=true;break;}
    if(!found)return v2;
    const char *owner=slash+1,*tail=strchr(owner,'/');unsigned char a[16],b[16];
    size_t len=tail?(size_t)(tail-owner):strlen(owner);
    if(!vr_agent_uuid_parse(owner,len,a))return v2;
    return vr_agent_uuid_parse(task,36,b)&&!memcmp(a,b,16)&&(v2||tail);
}
/* The original verify_original_read transaction, generalized from the exact
 * P2 proof. No upload/decoder/worker. Native proof is DB ownership; legacy
 * additionally verifies pinned regular FD/hash/size/live ledger and retains
 * the object/ref under the same caller transaction. */
static int original_pin(vr_db_transaction *tx,const char *root,const char *task,const char *kind,
                        const char *key,const atomic_bool *cancel,vr_error *e){
    if(!vr_publish_task_media_key(task,key))return fail(e,409,"conflict: storage key does not match task namespace");
    if(!strncmp(key,"v2/",3U))return 200;
    vr_db_result *r=NULL;int fd=-1,status=500;uint64_t opened=0,actual=0;char sha[65],bytes[32];
    const char *p[]={task,kind,key};
    if(!q(tx,"SELECT a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id"
        " WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND a.storage_key=$3 AND t.runtime_owner='rust'"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a",3,p,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=fail(e,409,"conflict: original asset does not belong to Rust task");goto done;}
    if(!active(cancel,e)){status=503;goto done;}
    fd=vr_storage_open_file(root,key,&opened,e);
    if(fd<0){
        if(e->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(e->message,"symbolic link in storage path"))
            status=fail(e,400,"invalid input: symbolic link in storage path");
        else if(e->code==VR_ERROR_INTERNAL&&!e->system_errno&&!strcmp(e->message,"storage file is unavailable"))
            status=fail(e,409,"conflict: original asset is not a regular file");
        goto done;
    }
    if(!vr_storage_fd_sha256_controlled(fd,sha,&actual,hash_active,(void *)cancel,e)){
        if(cancel&&atomic_load(cancel))status=503;
        goto done;
    }
    snprintf(bytes,sizeof(bytes),"%llu",(unsigned long long)actual);
    const char *expected=vr_db_result_value(r,0,0,NULL),*size=vr_db_result_value(r,0,1,NULL);
    if(!actual||actual!=opened||(expected&&*expected&&strcasecmp(expected,sha))||(size&&strcmp(size,bytes))){
        status=fail(e,409,"conflict: original asset checksum or size mismatch");goto done;
    }
    vr_db_result_free(r);r=NULL;
    const char *obj[]={key,sha,bytes};
    if(!q(tx,"SELECT state='live' AND checksum_sha256=$2::text AND size_bytes=$3::bigint"
        " FROM storage_objects WHERE storage_key=$1::text FOR UPDATE",3,obj,&r,e))goto done;
    if(vr_db_result_rows(r)&&!col(r,0,0,"t")){status=fail(e,409,"conflict: original asset registry identity mismatch");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!active(cancel,e)){status=503;goto done;}
    if(!q(tx,"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1::text,$2::text,$3::bigint,'live',now()+interval '2 days')"
        " ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST(storage_objects.retain_until,EXCLUDED.retain_until)"
        " WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=EXCLUDED.checksum_sha256"
        " AND storage_objects.size_bytes=EXCLUDED.size_bytes",3,obj,&r,e))goto done;
    unsigned long changed=0;if(!vr_db_result_affected_rows(r,&changed))goto done;
    if(changed!=1){status=fail(e,409,"conflict: original asset registry identity mismatch");goto done;}
    if(!cmd(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1::text,'task',$2::uuid,$3::text) ON CONFLICT DO NOTHING",3,(const char *const[]){key,task,kind},false,e))goto done;
    status=200;
done:
    if(fd>=0)(void)close(fd);
    vr_db_result_free(r);return status;
}
static int owned(vr_db_transaction *tx,const char *task,const char *kind,const char *key,
                 bool live,const char *detail,vr_error *e){
    bool exists=false;const char *p[]={task,kind,key};
    const char *sql=live?
        "SELECT EXISTS(SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live' WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND a.storage_key=$3)":
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text=$2 AND storage_key=$3)";
    if(!predicate(tx,sql,3,p,&exists,e))return 500;
    return exists?200:fail(e,409,detail);
}
static int file_nonempty(const char *root,const char *key,const char *missing,const char *empty,vr_error *e){
    uint64_t size=0;int fd=vr_storage_open_file(root,key,&size,e);
    if(fd<0){
        if(e->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(e->message,"symbolic link in storage path"))
            return fail(e,400,"invalid input: symbolic link in storage path");
        if(e->code==VR_ERROR_INTERNAL&&!e->system_errno&&!strcmp(e->message,"storage file is unavailable"))
            return fail(e,409,empty);
        return fail(e,409,missing);
    }
    (void)close(fd);return size?200:fail(e,409,empty);
}
/* Validate every historical expected target before checking membership.
 * Rust's keys() allows up to 64, string/nonempty account or default,
 * optional matching key and rejects duplicate keys. Conservative bounds
 * never silently truncate old history. */
static int targets(const char *raw,const char *want,bool allow_empty,bool *found,vr_error *e){
    *found=false;yyjson_doc *d=document(raw,JSON_MAX);if(!d)return fail(e,501,"publish target receipt exceeds validation budget");
    yyjson_val *arr=yyjson_doc_get_root(d);size_t n=yyjson_arr_size(arr);int status=200;
    char *seen[64]={0};size_t i,max;yyjson_val *item;
    if(!yyjson_is_arr(arr)){status=fail(e,409,"conflict: publish batch expected_targets must be a list");goto done;}
    if(!n&&allow_empty)goto done;
    if(!n||n>64){status=fail(e,409,"conflict: publish batch target count outside 1..64");goto done;}
    yyjson_arr_foreach(arr,i,max,item){
        yyjson_val *pv=yyjson_obj_get(item,"platform"),*av=yyjson_obj_get(item,"account_id"),*kv=yyjson_obj_get(item,"key");
        const char *p=yyjson_get_str(pv),*a=yyjson_get_str(av),*k=yyjson_get_str(kv);
        if(!platform(p,false)||yyjson_get_len(pv)!=strlen(p)){status=fail(e,409,"conflict: invalid original publish target platform");goto done;}
        size_t al=a?yyjson_get_len(av):0,pl=strlen(p);
        if(!al){a="default";al=7;}
        if(al>JSON_MAX||memchr(a,0,al)){status=fail(e,501,"publish target identity exceeds validation budget");goto done;}
        seen[i]=malloc(pl+al+2U);if(!seen[i]){status=500;goto done;}
        memcpy(seen[i],p,pl);seen[i][pl]=':';memcpy(seen[i]+pl+1,a,al);seen[i][pl+1+al]=0;
        if(k&&yyjson_get_len(kv)&&(yyjson_get_len(kv)!=pl+al+1U||memcmp(k,seen[i],pl+al+1U))){
            status=fail(e,409,"conflict: publish target key does not match its platform/account");goto done;
        }
        for(size_t j=0;j<i;j++)if(!strcmp(seen[j],seen[i])){status=fail(e,409,"conflict: duplicate publish target in batch");goto done;}
        if(!strcmp(seen[i],want))*found=true;
    }
done:
    for(size_t j=0;j<64;j++)free(seen[j]);yyjson_doc_free(d);return status;
}
static int history(vr_db_transaction *tx,const char *task,const char *exclude,
                   const char *target,const char *detail,vr_error *e){
    vr_db_result *r=NULL;const char *p[]={task,exclude};int status=500;
    yyjson_doc *doc=NULL;
    const char *sql=exclude?
        "WITH rows AS (SELECT expected_targets FROM publish_batches WHERE task_id=$1::uuid AND id<>$2::uuid AND state IN ('active','succeeded','partial_failed') LIMIT 1025),"
        " size AS (SELECT count(*) AS n,COALESCE(sum(octet_length(expected_targets::text)),0) AS bytes FROM rows)"
        " SELECT CASE WHEN n<=1024 AND bytes<=2000000 THEN (SELECT COALESCE(jsonb_agg(expected_targets),'[]'::jsonb)::text FROM rows) END FROM size":
        "WITH rows AS (SELECT expected_targets FROM publish_batches WHERE task_id=$1::uuid AND $2::uuid IS NULL LIMIT 1025),"
        " size AS (SELECT count(*) AS n,COALESCE(sum(octet_length(expected_targets::text)),0) AS bytes FROM rows)"
        " SELECT CASE WHEN n<=1024 AND bytes<=2000000 THEN (SELECT COALESCE(jsonb_agg(expected_targets),'[]'::jsonb)::text FROM rows) END FROM size";
    if(!q(tx,sql,2,p,&r,e))goto done;
    const char *raw=vr_db_result_value(r,0,0,NULL);doc=document(raw,JSON_MAX);
    if(!doc||!yyjson_is_arr(yyjson_doc_get_root(doc))||yyjson_arr_size(yyjson_doc_get_root(doc))>HISTORY_MAX){
        status=fail(e,501,"publication batch history exceeds validation budget");goto done;
    }
    size_t i,max;yyjson_val *value;yyjson_arr_foreach(yyjson_doc_get_root(doc),i,max,value){
        char *item=yyjson_val_write(value,0,NULL);if(!item)goto done;
        bool found=false;status=targets(item,target,true,&found,e);free(item);
        if(status!=200)goto done;status=500;
        if(found){status=fail(e,409,detail);goto done;}
    }
    status=200;
done:yyjson_doc_free(doc);vr_db_result_free(r);return status;
}
static bool part_document(const vr_bili_prepared_publish *x){
    yyjson_doc *d=document(x->video_parts_json,JSON_MAX);if(!d)return false;
    yyjson_val *a=yyjson_doc_get_root(d);size_t n=yyjson_arr_size(a);
    bool ok=yyjson_is_arr(a)&&((x->part_count==1U&&n==0U)||(x->part_count==2U&&n==2U));
    for(size_t i=0;ok&&i<n;i++){
        yyjson_val *v=yyjson_arr_get(a,i),*video=yyjson_obj_get(v,"video");
        ok=yyjson_equals_str(yyjson_obj_get(video,"type"),"storage")&&
            yyjson_equals_str(yyjson_obj_get(video,"key"),x->parts[i].key)&&
            yyjson_equals_str(yyjson_obj_get(v,"title"),x->parts[i].title);
    }
    yyjson_doc_free(d);return ok;
}
static bool bili_valid(const vr_bili_prepared_publish *x){
    if(!x||!uuid(x->task_id)||!x->storage_root||!*x->storage_root||
       (x->account_id&&!uuid(x->account_id))||(x->cookie_fingerprint&&!fp(x->cookie_fingerprint))||
       (x->account_id&&!x->cookie_fingerprint)||!key_valid(x->video_key)||
       (x->cover_key&&!key_valid(x->cover_key))||!x->typeid_mode||
       (strcmp(x->typeid_mode,"meta")&&strcmp(x->typeid_mode,"bilibili_predict")&&strcmp(x->typeid_mode,"ai_summary"))||
       !object(x->archive_meta_json,META_MAX,true)||x->part_count<1U||x->part_count>2U)return false;
    for(size_t i=0;i<x->part_count;i++)if(!key_valid(x->parts[i].key)||!x->parts[i].title)return false;
    if(strcmp(x->parts[0].key,x->video_key)||(x->part_count==2U&&!strcmp(x->parts[0].key,x->parts[1].key)))return false;
    if(x->part_count==1U&&*x->parts[0].title)return false;
    return part_document(x);
}
static bool social_valid(const vr_social_prepared_publish *x){
    return x&&uuid(x->task_id)&&platform(x->platform,true)&&uuid(x->account_id)&&
        key_valid(x->video_key)&&(!x->cover_key||key_valid(x->cover_key))&&x->storage_root&&*x->storage_root&&
        object(x->metadata_json,META_MAX,true)&&object(x->options_json,OPTIONS_MAX,false)&&fp(x->fingerprint);
}
static bool output(vr_db_result *r,size_t row,size_t column,char **body){
    size_t n=0;const char *v=vr_db_result_value(r,row,column,&n);if(!v||!n||n>JSON_MAX)return false;
    *body=strndup(v,n);return *body!=NULL;
}
/* Existing receipt is returned only after the same typed fields and original
 * task/account/batch guards. Empty/nonobject response is Rust's null. */
static bool bili_receipt(vr_db_transaction *tx,const char *id,char **body,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=q(tx,"SELECT CASE WHEN octet_length(COALESCE(response_json,'null'::jsonb)::text)<=2097152"
        " AND NOT COALESCE(jsonb_path_exists(response_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")'),false)"
        " AND NOT COALESCE(jsonb_path_exists(response_json,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))'),false) THEN"
        " jsonb_build_object('job_id',id,'state',state::text,'aid',aid,'bvid',bvid,'response',"
        " CASE WHEN jsonb_typeof(response_json)='object' AND response_json<>'{}'::jsonb THEN response_json END)::text END"
        " FROM publish_jobs WHERE id=$1::uuid",1,&id,&r,e)&&vr_db_result_rows(r)==1&&output(r,0,0,body);
    vr_db_result_free(r);return ok;
}

/* A verified parent never escapes its owning transaction. Public
 * caller-owned Bilibili tx still rejects every parent UUID. */
typedef struct {
    char task[37],flow[37],job[37],lease[37],generation[16];
    vr_db_transaction *owner_tx;
    bool verified;
} locked_auto_parent;
static int lock_auto_parent(vr_db_transaction *tx,const char *task,
    const vr_publish_auto_parent *in,locked_auto_parent *out,vr_error *e){
    memset(out,0,sizeof(*out));
    if(!in||!uuid(in->task_id)||strcmp(in->task_id,task)||!in->stage||strcmp(in->stage,"publish")||
       !uuid(in->workflow_id)||!uuid(in->job_id)||!uuid(in->lease_token))
        return fail(e,409,"conflict: invalid automatic publication parent");
    memcpy(out->task,in->task_id,37);memcpy(out->flow,in->workflow_id,37);
    memcpy(out->job,in->job_id,37);memcpy(out->lease,in->lease_token,37);
    int len=snprintf(out->generation,sizeof(out->generation),"%" PRId32,in->generation);
    if(len<1||(size_t)len>=sizeof(out->generation))return fail(e,501,"automatic publication parent generation is not qualified");
    vr_db_result *r=NULL;bool flow=false,job=false;int status=500;
    const char *flow_params[]={out->flow,out->task,out->generation};
    /* Task -> workflow -> job. Check the job even if flow is not running,
     * as the original Rust transaction does. */
    if(!q(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer AND current_stage='publish' FOR UPDATE",3,flow_params,&r,e))goto done;
    flow=vr_db_result_rows(r)==1&&col(r,0,0,"running");
    vr_db_result_free(r);r=NULL;
    const char *job_params[]={out->job,out->flow,out->task,out->lease,out->generation};
    if(!q(tx,"SELECT id::text FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid"
        " AND stage='publish' AND state='running' AND lease_token=$4::uuid AND lease_until>now()"
        " AND generation=$5::integer AND isfinite(lease_until) AND lease_until>clock_timestamp() FOR UPDATE",5,job_params,&r,e))goto done;
    job=vr_db_result_rows(r)==1&&col(r,0,0,out->job);
    if(!flow||!job){status=fail(e,409,"conflict: automatic publish stage lease lost");goto done;}
    out->owner_tx=tx;out->verified=true;status=200;
done:
    vr_db_result_free(r);return status;
}
/* Rust compares lease with transaction now(). Additional wall-clock /
 * finite / job generation proof holds slow or corrupt leases safely. */
static int current_auto_parent(vr_db_transaction *tx,const locked_auto_parent *p,vr_error *e){
    if(!p||!p->verified||p->owner_tx!=tx)return fail(e,501,"automatic publication parent proof is not qualified");
    bool current=false;const char *params[]={p->job,p->flow,p->task,p->lease,p->generation};
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
       " WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid AND j.lease_token=$4::uuid"
       " AND j.generation=$5::integer AND w.generation=$5::integer AND w.task_id=$3::uuid"
       " AND j.stage='publish' AND w.current_stage='publish' AND j.state='running' AND w.state='running'"
       " AND isfinite(j.lease_until) AND j.lease_until>now() AND j.lease_until>clock_timestamp())",5,params,&current,e))return 500;
    return current?200:fail(e,409,"conflict: automatic publish stage lease lost");
}
static int awaiting_auto_parent(vr_db_transaction *tx,const locked_auto_parent *p,const char *batch,vr_error *e){
    int status=current_auto_parent(tx,p,e);if(status!=200)return status;
    char ticket[64],event_id[37];int n=snprintf(ticket,sizeof(ticket),"native-batch:%s",batch);
    if(n<1||(size_t)n>=sizeof(ticket)||!uuid4(event_id))return 500;
    const char *params[]={p->job,ticket,p->flow,p->task,p->lease,p->generation};
    vr_db_result *r=NULL;unsigned long affected=0;
    bool ok=q(tx,"UPDATE vr2_jobs SET state='awaiting',external_ticket=$2::text,lease_token=NULL,lease_until=NULL,updated_at=now()"
       " WHERE id=$1::uuid AND workflow_id=$3::uuid AND task_id=$4::uuid AND lease_token=$5::uuid"
       " AND generation=$6::integer AND stage='publish' AND state='running'"
       " AND isfinite(lease_until) AND lease_until>now() AND lease_until>clock_timestamp()",6,params,&r,e)
       &&vr_db_result_affected_rows(r,&affected);
    vr_db_result_free(r);if(!ok)return 500;
    if(affected!=1)return fail(e,409,"conflict: automatic publish stage lease lost");
    if(!cmd(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
       " VALUES($1::uuid,$2::uuid,$3::uuid,'job.awaiting',jsonb_build_object('ticket',$4::text))",
       4,(const char *const[]){event_id,p->flow,p->job,ticket},true,e))return 500;
    return 200;
}
static int bili_publish_prepared_tx_core(vr_db_transaction *tx,const vr_bili_prepared_publish *x,const char *batch_id,
    bool task_action,const char *auto_flow,const locked_auto_parent *parent,vr_bili_direct_locked_check direct_check,void *direct_context,
    const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!tx)return fail(e,500,"internal server error");
    *response=NULL;
#if !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    if(parent)return fail(e,501,"automatic publication admission is not enabled");
#endif
    if(!bili_valid(x)||(batch_id&&!uuid(batch_id))||(task_action&&batch_id)||
       (parent&&(!parent->verified||parent->owner_tx!=tx||!batch_id||task_action||strcmp(parent->task,x->task_id))))
        return fail(e,501,"Bilibili prepared admission proof is not qualified");
    if(!active(cancel,e))return 503;
    vr_db_result *r=NULL;int status=500;bool yes=false,active_batch=true;
    char task_state[32],batch[37],job[37],workflow[37],stage[37],inbox[37],generation[16],target[64],operation[64],stage_op[96];
    const char *task=x->task_id,*account=x->account_id,*bound=batch_id,*t[]={task};
    snprintf(target,sizeof(target),"bilibili:%s",account?account:"default");
    if(!q(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,t,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=fail(e,404,"resource not found: Rust-owned task not found");goto done;}
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
    if(!v||n>=sizeof(task_state))goto done;memcpy(task_state,v,n);task_state[n]=0;
    vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT source_license::text<>'unknown' FROM tasks WHERE id=$1::uuid",1,t,&yes,e))goto done;
    if(!yes){status=fail(e,409,"conflict: Bilibili publication requires a licensed source");goto done;}
    if(bound){
        if(!q(tx,"SELECT task_id::text,state::text,CASE WHEN octet_length(expected_targets::text)<=2097152 THEN expected_targets::text END"
            " FROM publish_batches WHERE id=$1::uuid FOR UPDATE",1,&bound,&r,e))goto done;
        if(!vr_db_result_rows(r)){status=fail(e,400,"invalid input: publish batch does not exist");goto done;}
        if(!col(r,0,0,task)){status=fail(e,400,"invalid input: publish batch does not belong to this task");goto done;}
        active_batch=col(r,0,1,"active");
        status=targets(vr_db_result_value(r,0,2,NULL),target,false,&yes,e);if(status!=200)goto done;status=500;
        if(!yes){status=fail(e,400,"invalid input: Bilibili default account is not an expected batch target");goto done;}
        vr_db_result_free(r);r=NULL;
    }
    const char *a[]={task,account};
    if(!q(tx,"SELECT id::text,batch_id::text FROM publish_jobs WHERE task_id=$1::uuid AND platform='bilibili'"
        " AND (($2::uuid IS NULL AND account_id IS NULL AND bili_account_id IS NULL)"
        " OR ($2::uuid IS NOT NULL AND (account_id=$2::uuid OR (account_id IS NULL AND bili_account_id=$2::uuid))))"
        " AND state::text IN ('published','submitting','submitted','unknown') ORDER BY updated_at DESC,created_at DESC,id DESC LIMIT 1",2,a,&r,e))goto done;
    if(vr_db_result_rows(r)){
        const char *previous=vr_db_result_value(r,0,1,NULL);
        if(!task_action&&!equal_optional(previous,bound)){status=fail(e,409,"conflict: previous Bilibili publish belongs to a different batch; reconcile before reusing it");goto done;}
        v=vr_db_result_value(r,0,0,&n);if(!v||n!=36)goto done;memcpy(job,v,36);job[36]=0;
        vr_db_result_free(r);r=NULL;if(bili_receipt(tx,job,response,e))status=200;goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!q(tx,"SELECT id::text FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1' LIMIT 1",1,t,&r,e))goto done;
    if(vr_db_result_rows(r)&&!equal_optional(vr_db_result_value(r,0,0,NULL),bound)){
        status=fail(e,409,"conflict: task belongs to a native mixed publication batch");goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!active_batch){status=fail(e,409,"conflict: publish batch is no longer active");goto done;}
    if(bound){
        status=history(tx,task,bound,target,"conflict: another Bilibili batch owns this default account target",e);
        if(status!=200)goto done;status=500;
    }
    if(!strcmp(task_state,"CANCELED")||(!bound&&(!strcmp(task_state,"PUBLISHED")||!strcmp(task_state,"PUBLISHING")))){
        status=fail(e,409,"conflict: terminal or already publishing task cannot publish again");goto done;
    }
    if(parent||auto_flow){
        if(parent){status=current_auto_parent(tx,parent,e);if(status!=200)goto done;status=500;}
        const char *ap[]={task,account,auto_flow?auto_flow:parent->flow};
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
            " WHERE j.task_id=$1::uuid AND w.id<>$3::uuid AND j.stage='publish'"
            " AND j.state IN ('pending','running','awaiting','unknown','succeeded')"
            " AND (w.configuration->'bilibili_direct_v1' IS NULL OR w.configuration->'bilibili_direct_v1'->>'account_id' IS NOT DISTINCT FROM $2::text))",3,ap,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: another Rust publisher already owns or completed this task");goto done;}
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND id<>$3::uuid"
            " AND state IN ('running','paused','unknown') AND (configuration->'bilibili_direct_v1' IS NULL OR"
            " configuration->'bilibili_direct_v1'->>'account_id' IS NOT DISTINCT FROM $2::text))",3,ap,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: another workflow owns this task");goto done;}
    }else{
        const char *ap[]={task,account};
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
            " WHERE j.task_id=$1::uuid AND j.stage='publish'"
            " AND j.state IN ('pending','running','awaiting','unknown','succeeded')"
            " AND (w.configuration->'bilibili_direct_v1' IS NULL OR w.configuration->'bilibili_direct_v1'->>'account_id' IS NOT DISTINCT FROM $2::text))",2,ap,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: another Rust publisher already owns or completed this task");goto done;}
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid"
            " AND state IN ('running','paused','unknown') AND (configuration->'bilibili_direct_v1' IS NULL OR"
            " configuration->'bilibili_direct_v1'->>'account_id' IS NOT DISTINCT FROM $2::text))",2,ap,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: another workflow owns this task");goto done;}
    }
    if(direct_check){
        if(task_action||parent){status=fail(e,501,"Bilibili direct locked proof not qualified");goto done;}
        status=direct_check(direct_context,tx,x,bound,cancel,e);
        if(status!=200)goto done;status=500;
        if(!active(cancel,e)){status=503;goto done;}
    }
    for(size_t i=0;i<x->part_count;i++){
        const char *kind=i?"video_dubbed":"video_final";
        status=owned(tx,task,kind,x->parts[i].key,false,i?"conflict: Bilibili video_dubbed asset does not belong to the task":
            "conflict: Bilibili video_final asset does not belong to the task",e);if(status!=200)goto done;
        status=original_pin(tx,x->storage_root,task,kind,x->parts[i].key,cancel,e);if(status!=200)goto done;status=500;
    }
    if(x->cover_key){
        status=owned(tx,task,"cover_image",x->cover_key,false,"conflict: Bilibili cover_image asset does not belong to the task",e);if(status!=200)goto done;
        status=original_pin(tx,x->storage_root,task,"cover_image",x->cover_key,cancel,e);if(status!=200)goto done;status=500;
    }
    if(x->part_count==2U){
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_dubbing_runs r JOIN vr2_jobs j ON j.id=r.job_id"
            " WHERE r.task_id=$1::uuid AND r.output_video_key=$2 AND r.model_status='succeeded' AND j.state='succeeded' AND j.stage='dubbing')",
            2,(const char *const[]){task,x->parts[1].key},&yes,e))goto done;
        if(!yes){status=fail(e,409,"conflict: P2 dubbing job has not succeeded for this task");goto done;}
    }
    for(size_t i=0;i<x->part_count;i++){
        status=file_nonempty(x->storage_root,x->parts[i].key,"conflict: Bilibili video part file missing","conflict: Bilibili video part empty",e);
        if(status!=200)goto done;status=500;
    }
    if(x->cover_key){
        status=file_nonempty(x->storage_root,x->cover_key,"conflict: Bilibili cover file missing","conflict: Bilibili cover empty",e);
        if(status!=200)goto done;status=500;
    }
    if(task_action){
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
            " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND batch_id IS NULL)",1,t,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: unbatched publication history requires reconciliation before a new target batch");goto done;}
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND platform='bilibili'"
            " AND (($2::uuid IS NULL AND account_id IS NULL AND bili_account_id IS NULL) OR"
            " ($2::uuid IS NOT NULL AND (account_id=$2::uuid OR (account_id IS NULL AND bili_account_id=$2::uuid)))))",2,a,&yes,e))goto done;
        if(yes){status=fail(e,409,"conflict: previous Bilibili receipt requires reconciliation");goto done;}
        status=history(tx,task,NULL,target,"conflict: previous Bilibili target batch requires reconciliation",e);
        if(status!=200)goto done;status=500;
        if(!uuid4(batch))goto done;
        const char *p[]={batch,task,account,x->video_key,x->video_parts_json,x->cover_key,x->archive_meta_json,x->typeid_mode,target};
        if(!cmd(tx,"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json,cleanup_delivery_version)"
            " VALUES($1::uuid,$2::uuid,'active',jsonb_build_array(jsonb_build_object('key',$9::text,'platform','bilibili','account_id',$3::uuid)),"
            " jsonb_build_object('platforms',jsonb_build_array('bilibili'),'account_id',$3::uuid,'video_key',$4::text,"
            " 'video_parts',$5::jsonb,'cover_key',$6::text,'meta',$7::jsonb,'typeid_mode',$8::text),'{}'::jsonb,2)",9,p,true,e))goto done;
        if(!cmd(tx,"UPDATE tasks SET active_publish_batch_id=$2::uuid WHERE id=$1::uuid",2,(const char *const[]){task,batch},true,e))goto done;
        bound=batch;
    }
    if(!active(cancel,e)){status=503;goto done;}
    if(auto_flow){
        if(!q(tx,"SELECT generation::text FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid"
            " AND state='running' AND current_stage='publish' AND configuration->'youtube_auto_policy_v1'='true'::jsonb"
            " AND NOT configuration ? 'bilibili_direct_v1' FOR UPDATE",2,(const char *[]){auto_flow,task},&r,e))goto done;
    }else if(!q(tx,"SELECT (COALESCE(MAX(generation),0)+1)::text FROM vr2_workflows WHERE task_id=$1::uuid",1,t,&r,e))goto done;
    v=vr_db_result_value(r,0,0,&n);if(!v||!n||n>=sizeof(generation))goto done;memcpy(generation,v,n);generation[n]=0;
    vr_db_result_free(r);r=NULL;
    if(!uuid4(workflow)||!uuid4(job)||!uuid4(stage)||!uuid4(inbox))goto done;
    snprintf(operation,sizeof(operation),"publish-job:%s",job);
    snprintf(stage_op,sizeof(stage_op),"vr2:%s:publish:%s",workflow,generation);
    const char *wp[]={auto_flow?auto_flow:workflow,task,generation,job,x->archive_meta_json,x->parts[0].key,x->parts[0].title,
        x->part_count==2U?x->parts[1].key:NULL,x->part_count==2U?x->parts[1].title:NULL,x->cover_key,x->typeid_mode,account,x->cookie_fingerprint};
    if(!q(tx,"SELECT $1::uuid,$2::uuid,$3::int,jsonb_build_object('auto_publish_platforms',jsonb_build_array('bilibili'),"
        "'bilibili_direct_v1',jsonb_build_object("
        "'publish_job_id',$4::uuid,'meta',$5::jsonb,'parts',jsonb_build_array(jsonb_build_object('key',$6::text,'title',$7::text,'kind','video_final'))"
        "|| CASE WHEN $8::text IS NULL THEN '[]'::jsonb ELSE jsonb_build_array(jsonb_build_object('key',$8::text,'title',$9::text,'kind','video_dubbed')) END,"
        "'cover_key',$10::text,'typeid_mode',$11::text,'account_id',$12::uuid,'cookie_fingerprint',$13::text))",13,wp,&r,e)||!vr_db_result_rows(r))goto done;
    const char *binding=vr_db_result_value(r,0,3,NULL);
    if(!binding||!cmd(tx,auto_flow?
        "UPDATE vr2_workflows SET configuration=(configuration-'parallel_youdub')||$4::jsonb,updated_at=now()"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::int":
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " VALUES($1::uuid,$2::uuid,$3::int,'running','publish',jsonb_build_object('auto_publish',true)||$4::jsonb)",
        4,(const char *[]){wp[0],task,generation,binding},true,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!auto_flow&&!cmd(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,'publish',$4::int,$5::text,'{}'::jsonb,1,'rust-v2')",
        5,(const char *const[]){stage,workflow,task,generation,stage_op},true,e))goto done;
    const char *pj[]={job,task,bound,account,x->archive_meta_json,x->video_key,x->video_parts_json,x->typeid_mode,x->cover_key,operation};
    if(!cmd(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,meta_json,cover_key,state,operation_key,lease_owner,lease_until)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,'bilibili',$4::uuid,$4::uuid,jsonb_build_object('meta',$5::jsonb,"
        " 'video',jsonb_build_object('type','storage','key',$6::text),'video_parts',$7::jsonb,'account_id',$4::uuid,'platform','bilibili','typeid_mode',$8::text),"
        " $9::text,'submitting',$10::text,'rust-v2',now()+interval '48 hours')",10,pj,true,e))goto done;
    if(!cmd(tx,"INSERT INTO operation_inbox(id,operation_key,status,request_json,lease_owner,lease_until,runtime_engine)"
        " VALUES($1::uuid,$2::text,'processing','{}'::jsonb,'rust-v2',now()+interval '48 hours','python')",
        2,(const char *const[]){inbox,operation},true,e))goto done;
    if(!cmd(tx,"UPDATE tasks SET status='publishing'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",1,t,true,e))goto done;
    if(!bili_receipt(tx,job,response,e))goto done;
    status=200;
done:
    vr_db_result_free(r);
    if(status!=200){free(*response);*response=NULL;if(status==500)fail(e,500,"internal server error");}
    return status;
}
int vr_bili_youtube_bind_tx(vr_db_transaction *tx,const vr_bili_prepared_publish *x,const char *flow,
    const atomic_bool *cancel,vr_error *e){
    char *response=NULL;
    if(!uuid(flow))return fail(e,409,"invalid automatic workflow");
    int status=bili_publish_prepared_tx_core(tx,x,NULL,true,flow,NULL,NULL,NULL,cancel,&response,e);
    free(response);return status;
}
int vr_bili_publish_prepared_tx(vr_db_transaction *tx,const vr_bili_prepared_publish *x,const char *batch_id,
    bool task_action,const char *parent,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!tx)return fail(e,500,"internal server error");
    *response=NULL;
    if(parent)return fail(e,501,"Bilibili prepared admission proof is not qualified");
    return bili_publish_prepared_tx_core(tx,x,batch_id,task_action,NULL,NULL,NULL,NULL,cancel,response,e);
}
int vr_bili_publish_prepared_tx_locked_draft(vr_db_transaction *tx,const vr_bili_prepared_publish *x,
    const char *batch,vr_bili_direct_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"Bilibili locked direct output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1
    return fail(e,501,"Bilibili locked direct admission not qualified");
#else
    int authority=vr_bili_direct_locked_context_valid_draft(check,context,tx,x,batch,cancel,e);
    if(authority!=200)return authority;
#endif
    if(!tx||!check)return fail(e,501,"Bilibili locked direct proof not qualified");
    return bili_publish_prepared_tx_core(tx,x,batch,false,NULL,NULL,check,context,cancel,response,e);
}
static bool add_platform(char **body,const char *platform_name){
    yyjson_doc *d=document(*body,JSON_MAX);yyjson_mut_doc *m=NULL;char *out=NULL;
    if(d&&(m=yyjson_doc_mut_copy(d,NULL))){
        yyjson_mut_val *r=yyjson_mut_doc_get_root(m);
        if(yyjson_mut_obj_add_strcpy(m,r,"platform",platform_name))out=yyjson_mut_write(m,0,NULL);
    }
    yyjson_doc_free(d);yyjson_mut_doc_free(m);if(!out)return false;free(*body);*body=out;return true;
}
int vr_bili_publish_prepared(vr_db_pool *db,const vr_bili_prepared_publish *x,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!db)return fail(e,500,"internal server error");
    *response=NULL;vr_db_transaction *tx=NULL;int status=500;
    if(!vr_db_transaction_begin(db,&tx,e)||!cmd(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,e))goto done;
    status=vr_bili_publish_prepared_tx(tx,x,NULL,true,NULL,cancel,response,e);
    if(status!=200)goto done;status=500;
    if(!add_platform(response,"bilibili"))goto done;
    if(!active(cancel,e)){status=503;goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    if(tx&&!vr_db_transaction_rollback_checked(tx))status=500;
    if(status!=200){free(*response);*response=NULL;if(status==500)fail(e,500,"internal server error");}
    return status;
}

/* The preparation query sees only live native assets. Recheck under the
 * task lock and hold the asset/registry rows through insertion of the refs.
 * Legacy keys keep the original checksum and retention path. */
static int social_pin(vr_db_transaction *tx,const vr_social_prepared_publish *x,
    const char *kind,const char *key,const atomic_bool *cancel,vr_error *e){
    if(strncmp(key,"v2/",3U))return original_pin(tx,x->storage_root,x->task_id,kind,key,cancel,e);
    if(!vr_publish_task_media_key(x->task_id,key))
        return fail(e,409,"conflict: storage key does not match task namespace");
    if(!active(cancel,e))return 503;
    vr_db_result *r=NULL;
    const char *params[]={x->task_id,kind,key};
    bool ok=q(tx,"SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key"
        " WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND a.storage_key=$3 AND o.state='live'"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR SHARE OF a,o",3,params,&r,e);
    bool found=ok&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);
    if(!ok)return 500;
    return found?200:fail(e,409,"conflict: selected SAU asset is no longer live for the task");
}
static bool env_true(const char *name){const char *v=getenv(name);return v&&!strcmp(v,"true");}
static bool mixed_enabled(void){
    return env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");
}
static bool social_receipt(vr_db_transaction *tx,const char *id,char **body,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=q(tx,"SELECT jsonb_build_object('job_id',id,'platform',platform,'state',state,'account_id',account_id,"
        " 'external_id',external_id,'external_url',external_url,'sau_job_id',sau_job_id,'response',NULL,'attempt',attempt)::text"
        " FROM vr2_social_publish_intents WHERE id=$1::uuid",1,&id,&r,e)&&vr_db_result_rows(r)==1&&output(r,0,0,body);
    vr_db_result_free(r);return ok;
}
static int social_publish_prepared_core(vr_db_pool *db,const vr_social_prepared_publish *x,vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!db)return fail(e,500,"internal server error");*response=NULL;
    if(!social_valid(x)||mixed_enabled())return fail(e,501,"legacy SAU prepared admission proof is not qualified");
    if(!active(cancel,e))return 503;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int status=500;bool yes=false;char job[37],operation[64],lock[128];
    const char *task=x->task_id,*t[]={task};
    if(!vr_db_transaction_begin(db,&tx,e)||!cmd(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,e))goto done;
    if(!q(tx,"SELECT runtime_owner FROM tasks WHERE id=$1::uuid FOR UPDATE",1,t,&r,e))goto done;
    if(!vr_db_result_rows(r)||!col(r,0,0,"rust")){status=fail(e,409,"conflict: Rust task ownership changed");goto done;}
    vr_db_result_free(r);r=NULL;
    if(check){status=check(context,tx,NULL,x,NULL,cancel,e);if(status!=200)goto done;status=500;}
    status=social_pin(tx,x,"video_final",x->video_key,cancel,e);if(status!=200)goto done;status=500;
    if(x->cover_key){status=social_pin(tx,x,"cover_image",x->cover_key,cancel,e);if(status!=200)goto done;status=500;}
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,t,&yes,e))goto done;
    if(yes){status=fail(e,409,"conflict: mixed batch owns admission; use publish_all");goto done;}
    snprintf(lock,sizeof(lock),"v2:sau:%s:%s:%s",task,x->platform,x->account_id);
    if(!cmd(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))",1,(const char *const[]){lock},false,e))goto done;
    const char *p[]={task,x->platform,x->account_id};
    /* Rust decodes the complete SocialIntent before comparison, including
     * timestamps and opaque metadata/options. Hold corrupt or oversized
     * values conservatively instead of accepting a projected receipt. */
    if(!q(tx,"SELECT id::text,fingerprint,"
        " CASE WHEN octet_length(metadata::text)+octet_length(platform_options::text)>2097152 THEN 'held'"
        " WHEN jsonb_path_exists(metadata,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(platform_options,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(metadata,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
        " OR jsonb_path_exists(platform_options,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
        " THEN 'invalid'"
        " WHEN jsonb_path_exists(metadata,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
        " OR jsonb_path_exists(platform_options,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'held' ELSE 'ok' END,"
        " NOT EXISTS(SELECT 1 FROM unnest(ARRAY[dispatched_at,accepted_at,finished_at,created_at,updated_at]) AS t(v)"
        " WHERE v IS NOT NULL AND NOT isfinite(v)),"
        " NOT EXISTS(SELECT 1 FROM unnest(ARRAY[dispatched_at,accepted_at,finished_at,created_at,updated_at]) AS t(v)"
        " WHERE v IS NOT NULL AND isfinite(v) AND EXTRACT(YEAR FROM v AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999)"
        " FROM vr2_social_publish_intents WHERE task_id=$1::uuid AND platform=$2::text AND account_id=$3::uuid FOR UPDATE",3,p,&r,e))goto done;
    if(vr_db_result_rows(r)){
        if(vr_db_result_rows(r)!=1||col(r,0,2,"invalid")||!col(r,0,3,"t"))goto done;
        if(!col(r,0,2,"ok")||!col(r,0,4,"t")){status=fail(e,501,"social intent receipt exceeds validation proof");goto done;}
        if(!col(r,0,1,x->fingerprint)){status=fail(e,409,"conflict: this SAU account already has a distinct publish intent for the task");goto done;}
        size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);if(!v||n!=36)goto done;memcpy(job,v,36);job[36]=0;
        vr_db_result_free(r);r=NULL;
        if(!social_receipt(tx,job,response,e))goto done;
        /* Rust returns without tx.commit() on active replay. Drop any
         * provisional legacy pin/retention/reference mutation. */
        bool released=vr_db_transaction_rollback_checked(tx);tx=NULL;status=released?200:500;goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!active(cancel,e)){status=503;goto done;}
    if(!uuid4(job))goto done;snprintf(operation,sizeof(operation),"v2:sau:intent:%s",job);
    const char *args[]={job,operation,task,x->platform,x->account_id,x->video_key,x->cover_key,x->metadata_json,x->options_json,x->fingerprint};
    if(!cmd(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,stage,generation,status,"
        " sau_platform,sau_account_id,sau_video_key,sau_cover_key,request_json,sau_platform_options,sau_fingerprint,attempt_count,max_attempts)"
        " VALUES($1::uuid,$2::text,'rust-v2',$3::uuid,'sau_publish',0,'queued',$4::text,$5::uuid,$6::text,$7::text,"
        " $8::jsonb,$9::jsonb,$10::text,1,1)",10,args,true,e))goto done;
    const char *keys[]={x->video_key,x->cover_key},*roles[]={"social_video","social_cover"};
    for(size_t i=0;i<2;i++)if(keys[i]&&!cmd(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1::text,'v2_sau_publish',$2::uuid,$3::text) ON CONFLICT DO NOTHING",3,
        (const char *const[]){keys[i],job,roles[i]},false,e))goto done;
    if(!social_receipt(tx,job,response,e))goto done;
    if(!active(cancel,e)){status=503;goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    vr_db_result_free(r);
    if(tx&&!vr_db_transaction_rollback_checked(tx))status=500;
    if(status!=200){free(*response);*response=NULL;if(status==500)fail(e,500,"internal server error");}
    return status;
}
/* Original sau_worker_native_v1::enqueue durable admission only. Explicitly
 * not dispatch: native_pending is outside the old Python claim set. */
static int social_enqueue(vr_db_transaction *tx,const char *job,const char *operation,vr_error *e){
    char outbox[37],inbox[37];bool yes=false;
    if(!uuid4(outbox)||!uuid4(inbox))return 500;
    const char *p[]={outbox,job,operation};
    if(!cmd(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)"
        " SELECT $1::uuid,'publish.dispatch','publish_job',$2::uuid::text,'social_publisher.process_job',"
        " jsonb_build_object('args',jsonb_build_array($2::uuid::text),'queue','social_publish'),$3::text,'native_pending'"
        " WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$3::text)",3,p,false,e))return 500;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$1::text AND status IN ('native_pending','native_running','native_completed'))",1,&operation,&yes,e))return 500;
    if(!yes)return fail(e,409,"conflict: legacy SAU dispatch exists; drain or reconcile it before native cutover");
    if(!cmd(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json)"
        " VALUES($1::uuid,$2::text,'rust-sau-publish','pending',jsonb_build_object('job_id',$3::uuid)) ON CONFLICT(operation_key) DO NOTHING",
        3,(const char *const[]){inbox,operation,job},false,e))return 500;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key=$1::text AND runtime_engine='rust-sau-publish')",1,&operation,&yes,e))return 500;
    return yes?200:fail(e,409,"conflict: legacy operation owns SAU dispatch");
}

int vr_social_publish_prepared(vr_db_pool *db,const vr_social_prepared_publish *x,const atomic_bool *cancel,char **response,vr_error *e){
    return social_publish_prepared_core(db,x,NULL,NULL,cancel,response,e);
}
int vr_social_publish_prepared_locked_draft(vr_db_pool *db,const vr_social_prepared_publish *x,
    vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"publication locked output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1
    return fail(e,501,"publication locked proof not qualified");
#else
    int authority=vr_publish_locked_context_valid_draft(check,context,x?x->task_id:NULL,cancel,e);
    if(authority!=200)return authority;
#endif
    if(!check)return fail(e,501,"publication locked proof not qualified");
    return social_publish_prepared_core(db,x,check,context,cancel,response,e);
}
static int mixed_social(vr_db_transaction *tx,const vr_mixed_prepared_publish *x,const vr_mixed_prepared_target *target,
                        const char *batch,vr_error *e){
    vr_db_result *r=NULL;char *name=NULL;int status=500;bool busy=false;char job[37],operation[64];
    if(!q(tx,"SELECT name FROM accounts WHERE id=$1::uuid AND platform::text=$2 AND is_active AND check_state='valid' FOR UPDATE",
        2,(const char *const[]){target->account_id,target->platform},&r,e))goto done;
    if(!vr_db_result_rows(r)){status=fail(e,409,"conflict: SAU account missing, inactive or unvalidated");goto done;}
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);if(!v||n>JSON_MAX)goto done;
    name=strndup(v,n);if(!name)goto done;vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN ('pending','processing')"
        " AND request_json->>'platform'=$1::text AND request_json->>'account_name'=$2::text)",2,(const char *const[]){target->platform,name},&busy,e))goto done;
    if(busy){status=fail(e,409,"conflict: account is busy; wait for browser login");goto done;}
    if(!uuid4(job))goto done;snprintf(operation,sizeof(operation),"publish-job:%s",job);
    const char *p[]={job,x->task_id,batch,target->account_id,x->cover_key,target->platform,name,x->video_key,target->metadata_json,target->options_json,operation};
    if(!cmd(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,cover_key,meta_json,state,operation_key)"
        " SELECT $1::uuid,$2::uuid,$3::uuid,platform,id,$5::text,"
        " jsonb_build_object('platform',$6::text,'account_id',id,'account_name',$7::text,'video',jsonb_build_object('type','storage','key',$8::text),"
        " 'cover',CASE WHEN $5::text IS NULL THEN NULL ELSE jsonb_build_object('type','storage','key',$5::text) END,'meta',$9::jsonb,'platform_options',$10::jsonb),"
        " 'submitting',$11::text FROM accounts WHERE id=$4::uuid",11,p,true,e))goto done;
    status=social_enqueue(tx,job,operation,e);
done:vr_db_result_free(r);free(name);return status;
}
static bool mixed_valid(const vr_mixed_prepared_publish *x,bool automatic){
    if(!x||!uuid(x->task_id)||!x->storage_root||!*x->storage_root||!key_valid(x->video_key)||
       (x->cover_key&&!key_valid(x->cover_key))||!fp(x->fingerprint)||!x->target_count||x->target_count>4U)return false;
    bool bili=false;
    for(size_t i=0;i<x->target_count;i++){
        const vr_mixed_prepared_target *t=&x->targets[i];
        if(!platform(t->platform,false)||(t->account_id&&!uuid(t->account_id)))return false;
        for(size_t j=0;j<i;j++)if(!strcmp(x->targets[j].platform,t->platform))return false;
        if(!strcmp(t->platform,"bilibili")){
            bili=true;const vr_bili_prepared_publish *b=t->bilibili;
            if(!bili_valid(b)||strcmp(b->task_id,x->task_id)||strcmp(b->storage_root,x->storage_root)||
               strcmp(b->video_key,x->video_key)||!equal_optional(b->cover_key,x->cover_key)||!equal_optional(b->account_id,t->account_id))return false;
        }else if(t->bilibili||!t->account_id||!object(t->metadata_json,META_MAX,true)||!object(t->options_json,OPTIONS_MAX,false))return false;
    }
    return bili?(automatic||x->target_count>=2U):x->target_count<=3U;
}
static bool mixed_lists(const vr_mixed_prepared_publish *x,char **expected,char **platforms){
    *expected=NULL;*platforms=NULL;yyjson_mut_doc *d=yyjson_mut_doc_new(NULL),*p=yyjson_mut_doc_new(NULL);
    bool ok=false;if(!d||!p)goto done;
    yyjson_mut_val *a=yyjson_mut_arr(d),*b=yyjson_mut_arr(p);if(!a||!b)goto done;
    for(size_t i=0;i<x->target_count;i++){
        const vr_mixed_prepared_target *t=&x->targets[i];char key[64];
        snprintf(key,sizeof(key),"%s:%s",t->platform,t->account_id?t->account_id:"default");
        yyjson_mut_val *o=yyjson_mut_obj(d),*platform_value=yyjson_mut_strcpy(p,t->platform);
        if(!o||!platform_value||!yyjson_mut_obj_add_strcpy(d,o,"platform",t->platform)||
           !(t->account_id?yyjson_mut_obj_add_strcpy(d,o,"account_id",t->account_id):yyjson_mut_obj_add_null(d,o,"account_id"))||
           !yyjson_mut_obj_add_strcpy(d,o,"key",key)||!yyjson_mut_arr_append(a,o)||
           !yyjson_mut_arr_append(b,platform_value))goto done;
    }
    yyjson_mut_doc_set_root(d,a);yyjson_mut_doc_set_root(p,b);
    *expected=yyjson_mut_write(d,0,NULL);*platforms=yyjson_mut_write(p,0,NULL);ok=*expected&&*platforms;
done:
    yyjson_mut_doc_free(d);yyjson_mut_doc_free(p);
    if(!ok){free(*expected);free(*platforms);*expected=NULL;*platforms=NULL;}return ok;
}
static int mixed_publish_prepared_core(vr_db_pool *db,const vr_mixed_prepared_publish *x,
    const vr_publish_auto_parent *parent,vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!db)return fail(e,500,"internal server error");*response=NULL;
    if(!mixed_enabled())return fail(e,409,"conflict: native mixed publication requires native-only outbox and explicit native SAU/mixed opt-in");
#if !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    if(parent)return fail(e,501,"automatic publication admission is not enabled");
#endif
    if(!mixed_valid(x,parent!=NULL))return fail(e,501,"mixed publication prepared proof is not qualified");
    if(!active(cancel,e))return 503;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int status=500;bool ready=false,yes=false,missing=false;
    char batch[37],*expected=NULL,*platforms=NULL,*bili_response=NULL;const char *task=x->task_id,*t[]={task};
    locked_auto_parent locked={0};
    if(!vr_db_transaction_begin(db,&tx,e)||!cmd(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,e))goto done;
    if(!q(tx,"SELECT status::text FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND source_license::text<>'unknown' FOR UPDATE",1,t,&r,e))goto done;
    if(vr_db_result_rows(r))ready=col(r,0,0,"rendered")||col(r,0,0,"approved")||col(r,0,0,"ready_for_review")||col(r,0,0,"subtitle_ready");
    vr_db_result_free(r);r=NULL;
    if(!parent){
        /* Manual same locked mixed replay before new writes. Automatic
         * current claimed WorkItem never enters the manual replay shortcut. */
        status=vr_publish_mixed_receipt_tx(tx,task,x->fingerprint,cancel,response,&missing,e);
        if(status==200){status=500;goto commit;}
        if(!missing)goto done;status=500;vr_error_clear(e);
    }else{
        status=lock_auto_parent(tx,task,parent,&locked,e);
        if(status!=200)goto done;status=500;
    }
    if(!ready){status=fail(e,409,"conflict: mixed admission requires a licensed, ready Rust task");goto done;}
    if(parent){
        status=current_auto_parent(tx,&locked,e);if(status!=200)goto done;status=500;
        const char *occupied[]={task,locked.flow,locked.job};
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid)"
            " OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)"
            " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
            " OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND id<>$2::uuid AND state IN ('running','paused','unknown'))"
            " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND id<>$3::uuid AND stage='publish' AND state IN ('pending','running','awaiting','unknown','succeeded'))",3,occupied,&yes,e))goto done;
    }else if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown'))"
        " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage='publish' AND state IN ('pending','running','awaiting','unknown','succeeded'))",1,t,&yes,e))goto done;
    if(yes){status=fail(e,409,"conflict: existing publication or active workflow requires reconciliation before mixed admission");goto done;}
    if(check){
        status=check(context,tx,x,NULL,parent,cancel,e);if(status!=200)goto done;status=500;
        if(parent){status=current_auto_parent(tx,&locked,e);if(status!=200)goto done;status=500;}
        if(!active(cancel,e)){status=503;goto done;}
    }
    if(!uuid4(batch)||!mixed_lists(x,&expected,&platforms))goto done;
    if(parent){
        if(!cmd(tx,"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json,cleanup_delivery_version)"
            " VALUES($1::uuid,$2::uuid,'active',$3::jsonb,jsonb_build_object('runtime','rust-mixed-v1','fingerprint',$4::text,'platforms',$5::jsonb,"
            " 'auto_parent',jsonb_build_object('workflow_id',$6::uuid,'job_id',$7::uuid,'generation',$8::integer)),'{}'::jsonb,2)",
            8,(const char *const[]){batch,task,expected,x->fingerprint,platforms,locked.flow,locked.job,locked.generation},true,e))goto done;
    }else if(!cmd(tx,"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json,cleanup_delivery_version)"
        " VALUES($1::uuid,$2::uuid,'active',$3::jsonb,jsonb_build_object('runtime','rust-mixed-v1','fingerprint',$4::text,'platforms',$5::jsonb,'auto_parent',NULL),'{}'::jsonb,2)",
        5,(const char *const[]){batch,task,expected,x->fingerprint,platforms},true,e))goto done;
    /* Bilibili is inserted first within the SAME transaction. No commit
     * or worker handoff until all native targets and receipt are durable. */
    for(size_t i=0;i<x->target_count;i++)if(x->targets[i].bilibili){
        status=bili_publish_prepared_tx_core(tx,x->targets[i].bilibili,batch,false,NULL,parent?&locked:NULL,NULL,NULL,cancel,&bili_response,e);
        if(status!=200)goto done;status=500;free(bili_response);bili_response=NULL;
    }
    const char *keys[]={x->video_key,x->cover_key},*kinds[]={"video_final","cover_image"};
    for(size_t i=0;i<2;i++)if(keys[i]){
        status=original_pin(tx,x->storage_root,task,kinds[i],keys[i],cancel,e);if(status!=200)goto done;
        status=owned(tx,task,kinds[i],keys[i],true,"conflict: native publication asset no longer available",e);if(status!=200)goto done;
        status=file_nonempty(x->storage_root,keys[i],"conflict: native publication file missing or empty","conflict: native publication file missing or empty",e);
        if(status!=200)goto done;status=500;
    }
    for(size_t i=0;i<x->target_count;i++)if(!x->targets[i].bilibili){
        if(!active(cancel,e)){status=503;goto done;}
        status=mixed_social(tx,x,&x->targets[i],batch,e);if(status!=200)goto done;status=500;
    }
    if(!cmd(tx,"UPDATE tasks SET active_publish_batch_id=$2::uuid,status='publishing',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",
        2,(const char *const[]){task,batch},true,e))goto done;
    if(parent){
        if(!active(cancel,e)){status=503;goto done;}
        status=awaiting_auto_parent(tx,&locked,batch,e);if(status!=200)goto done;status=500;
    }
    status=vr_publish_mixed_receipt_tx(tx,task,x->fingerprint,cancel,response,&missing,e);
    if(missing){status=fail(e,409,"conflict: mixed admission missing batch");goto done;}
    if(status!=200)goto done;status=500;
commit:
    if(!active(cancel,e)){status=503;goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);free(expected);free(platforms);free(bili_response);
    vr_crypto_clear(&locked,sizeof(locked));
    if(status!=200){free(*response);*response=NULL;if(status==500)fail(e,500,"internal server error");}
    return status;
}

int vr_mixed_publish_prepared(vr_db_pool *db,const vr_mixed_prepared_publish *x,const atomic_bool *cancel,char **response,vr_error *e){
    return mixed_publish_prepared_core(db,x,NULL,NULL,NULL,cancel,response,e);
}
int vr_mixed_publish_prepared_auto(vr_db_pool *db,const vr_mixed_prepared_publish *x,
    const vr_publish_auto_parent *parent,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response)return fail(e,500,"internal server error");
    *response=NULL;
#if !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    return fail(e,501,"automatic publication admission is not enabled");
#endif
    if(!parent)return fail(e,409,"conflict: invalid automatic publication parent");
    return mixed_publish_prepared_core(db,x,parent,NULL,NULL,cancel,response,e);
}


int vr_mixed_publish_prepared_locked_draft(vr_db_pool *db,const vr_mixed_prepared_publish *x,
    const vr_publish_auto_parent *parent,vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"publication locked output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1
    return fail(e,501,"publication locked proof not qualified");
#else
    int authority=vr_publish_locked_context_valid_draft(check,context,x?x->task_id:NULL,cancel,e);
    if(authority!=200)return authority;
#endif
    if(!check)return fail(e,501,"publication locked proof not qualified");
    return mixed_publish_prepared_core(db,x,parent,check,context,cancel,response,e);
}
/* Original nonmixed publish_all intentionally permits per-target partial
 * results. Each accepted target owns its own durable intent transaction;
 * do not fabricate a shared batch or roll back a previous successful target.
 * Unknown/failed existing intent contributes an explicit error and result. */
static int social_publish_all_prepared_core(vr_db_pool *db,const vr_social_prepared_outcome *targets,
    size_t n,vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||!db)return fail(e,500,"internal server error");
    *response=NULL;
    if(!targets||!n||n>3U||mixed_enabled())return fail(e,501,"nonmixed publish_all prepared proof is not qualified");
    for(size_t i=0;i<n;i++){
        const vr_social_prepared_outcome *t=&targets[i];
        if(!platform(t->platform,true)||(!t->prepared&&!t->preparation_error)||
           (t->prepared&&t->preparation_error)||(t->prepared&&(!social_valid(t->prepared)||strcmp(t->platform,t->prepared->platform))))
            return fail(e,501,"nonmixed publish_all target proof is not qualified");
        for(size_t j=0;j<i;j++)if(!strcmp(targets[j].platform,t->platform))return fail(e,400,"invalid input: duplicate publish_all target");
    }
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return fail(e,500,"internal server error");
    yyjson_mut_val *results=yyjson_mut_obj(d),*errors=yyjson_mut_obj(d),*root=yyjson_mut_obj(d);
    int status=500;size_t ok=0,published=0;char *one=NULL;
    if(!results||!errors||!root)goto done;
    for(size_t i=0;i<n;i++){
        const vr_social_prepared_outcome *t=&targets[i];vr_error inner;
        if(!active(cancel,e)){status=503;goto done;}
        if(t->preparation_error){
            if(!yyjson_mut_obj_add_strcpy(d,errors,t->platform,t->preparation_error))goto done;
            continue;
        }
        vr_error_clear(&inner);
        int sc=social_publish_prepared_core(db,t->prepared,check,context,cancel,&one,&inner);
        if(sc!=200){
            if(check&&sc!=400&&sc!=404&&sc!=409){status=sc;*e=inner;goto done;}
            if(!yyjson_mut_obj_add_strcpy(d,errors,t->platform,inner.message))goto done;
            continue;
        }
        yyjson_doc *receipt=document(one,JSON_MAX);free(one);one=NULL;
        if(!receipt)goto done;
        yyjson_val *v=yyjson_doc_get_root(receipt),*state=yyjson_obj_get(v,"state");
        if(yyjson_equals_str(state,"failed")||yyjson_equals_str(state,"unknown")){
            if(!yyjson_mut_obj_add_str(d,errors,t->platform,"existing delivery requires manual verification")){
                yyjson_doc_free(receipt);goto done;
            }
        }else{
            ok++;if(yyjson_equals_str(state,"submitted")||yyjson_equals_str(state,"published"))published++;
        }
        yyjson_mut_val *copy=yyjson_val_mut_copy(d,v);yyjson_doc_free(receipt);
        if(!copy||!yyjson_mut_obj_add_val(d,results,t->platform,copy))goto done;
    }
    size_t err=yyjson_mut_obj_size(errors);
    if(!yyjson_mut_obj_add_null(d,root,"batch_id")||!yyjson_mut_obj_add_val(d,root,"results",results)||
       !yyjson_mut_obj_add_val(d,root,"errors",errors)||!yyjson_mut_obj_add_uint(d,root,"platform_count",n)||
       !yyjson_mut_obj_add_uint(d,root,"ok_count",ok)||!yyjson_mut_obj_add_uint(d,root,"error_count",err)||
       !yyjson_mut_obj_add_bool(d,root,"all_accepted",ok==n&&err==0)||!yyjson_mut_obj_add_bool(d,root,"has_any_accepted",ok>0)||
       !yyjson_mut_obj_add_bool(d,root,"all_published",published==n&&err==0)||
       !yyjson_mut_obj_add_bool(d,root,"all_succeeded",published==n&&err==0))goto done;
    yyjson_mut_doc_set_root(d,root);size_t len=0;*response=yyjson_mut_write(d,0,&len);
    if(!*response||len>JSON_MAX){free(*response);*response=NULL;goto done;}status=200;
done:
    free(one);yyjson_mut_doc_free(d);
    if(status!=200){free(*response);*response=NULL;if(status==500)fail(e,500,"internal server error");}
    return status;
}

int vr_social_publish_all_prepared(vr_db_pool *db,const vr_social_prepared_outcome *targets,size_t n,
    const atomic_bool *cancel,char **response,vr_error *e){
    return social_publish_all_prepared_core(db,targets,n,NULL,NULL,cancel,response,e);
}
int vr_social_publish_all_prepared_locked_draft(vr_db_pool *db,const vr_social_prepared_outcome *targets,size_t n,
    vr_publish_locked_check check,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"publication locked output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1
    return fail(e,501,"publication locked proof not qualified");
#else
    if(!targets||!n||n>3U)return fail(e,501,"publication locked targets not qualified");
    for(size_t i=0;i<n;i++)if(targets[i].prepared){
        int authority=vr_publish_locked_context_valid_draft(check,context,targets[i].prepared->task_id,cancel,e);
        if(authority!=200)return authority;
    }
#endif
    if(!check)return fail(e,501,"publication locked proof not qualified");
    return social_publish_all_prepared_core(db,targets,n,check,context,cancel,response,e);
}
