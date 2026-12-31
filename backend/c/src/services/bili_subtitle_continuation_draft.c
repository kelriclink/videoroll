#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_subtitle_continuation_draft.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include "bilibili_native_authority.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define KEY_MAX 1024U
/* No independent subtitle continuation registry authority is minted.
 * Fixture marker, namespace and callback pointers are not sufficient. */
static bool qualified_subtitle_registry_authority(void){return false;}
static bool enabled(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_SUBTITLE_CONTINUATION) && VR_ENABLE_QUALIFIED_BILI_SUBTITLE_CONTINUATION == 1
    return true;
#else
    return false;
#endif
}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){
    unsigned char b[16];return s&&strlen(s)==36U&&vr_agent_uuid_parse(s,36,b);
}
static bool equal_uuid(const char *a,const char *b){
    unsigned char x[16],y[16];return a&&b&&vr_agent_uuid_parse(a,strlen(a),x)&&vr_agent_uuid_parse(b,strlen(b),y)&&!memcmp(x,y,16);
}
static bool private_scope(const char *marker){
    if(!qualified_subtitle_registry_authority()||!enabled()||!uuid(marker))return false;
    static const char *paths[][2]={{"/proc/self/ns/net","/proc/1/ns/net"},{"/proc/self/ns/mnt","/proc/1/ns/mnt"}};
    for(size_t i=0;i<2;i++){char x[128],y[128];ssize_t n=readlink(paths[i][0],x,sizeof(x)),m=readlink(paths[i][1],y,sizeof(y));
       if(n<=0||m<=0||n>=(ssize_t)sizeof(x)||m>=(ssize_t)sizeof(y)||(n==m&&!memcmp(x,y,(size_t)n)))return false;}
    return true;
}
bool vr_bili_subtitle_enqueue_ready_draft(const char *marker){
#ifdef VR_BILI_PRODUCTION_WORKER
    return uuid(marker);
#else
    return private_scope(marker);
#endif
}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool one(vr_db_result *r){return vr_db_result_rows(r)==1U;}
static const char *value(vr_db_result *r,size_t i){return one(r)?vr_db_result_value(r,0,i,NULL):NULL;}
static bool col(vr_db_result *r,size_t i,const char *s){const char *v=value(r,i);return v&&!strcmp(v,s);}
static bool copy(vr_db_result *r,size_t i,char *out,size_t cap,bool nullable){
    size_t n=0;const char *v=one(r)?vr_db_result_value(r,0,i,&n):NULL;
    if(!v){if(nullable){*out=0;return true;}return false;}
    if(!n||n>=cap||memchr(v,0,n))return false;memcpy(out,v,n);out[n]=0;return true;
}
static bool change(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    unsigned long count=0;return q(tx,sql,n,p,r,e)&&vr_db_result_affected_rows(*r,&count)&&count==1U;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){return q(tx,sql,n,p,r,e);}
static bool marker(vr_db_transaction *tx,const char *m,vr_db_result **r,vr_error *e){
#ifdef VR_BILI_PRODUCTION_WORKER
    return q(tx,"SELECT " VR_BILI_NATIVE_LEASE_SQL "$1::uuid)",1,&m,r,e)&&col(*r,0,"t");
#else
    return q(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS(SELECT 1 FROM app_settings"
       " WHERE key='b137.synthetic.bili-worker' AND value_json=to_jsonb($1::text))",1,&m,r,e)&&col(*r,0,"t");
#endif
}
static bool start(vr_db_pool *db,const char *m,const atomic_bool *cancel,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return db&&private_scope(m)&&active(cancel)&&vr_db_transaction_begin(db,tx,e)&&marker(*tx,m,r,e)&&
       command(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&command(*tx,"SET LOCAL lock_timeout='2s'",0,NULL,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;return ok;}
static bool digest(const char *s){if(!s||strlen(s)!=64U)return false;for(size_t i=0;i<64;i++)if(!((s[i]>='a'&&s[i]<='f')||(s[i]>='0'&&s[i]<='9')))return false;return true;}
static bool bvid(const char *s){return s&&!strncmp(s,"BV",2)&&strlen(s)<=32U&&strlen(s)>=3U;}
static bool aid(const char *s,int64_t *out){
    if(!s||!*s)return false;const char *p=s;if(*p=='+')p++;if(!*p)return false;
    for(const char *q=p;*q;q++)if(*q<'0'||*q>'9')return false;
    char *end=NULL;errno=0;intmax_t n=strtoimax(s,&end,10);if(errno||!end||*end||n<=0||n>INT64_MAX)return false;
    *out=(int64_t)n;return true;
}
static bool key_owned(const char *task,const char *key){
    if(!key||strlen(key)>KEY_MAX||!vr_storage_key_valid(key,strlen(key)))return false;
    bool native=!strncmp(key,"v2/",3U);const char *a=key+(native?3U:0U),*slash=strchr(a,'/');
    if(!slash)return native;size_t n=(size_t)(slash-a);
    static const char *old[]={"raw","final","sub","work","log","meta","dub"},*modern[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    const char **allowed=native?modern:old;bool known=false;
    for(size_t i=0;i<7;i++)if(strlen(allowed[i])==n&&!memcmp(a,allowed[i],n))known=true;
    if(!known)return native;
    const char *owner=slash+1U,*leaf=strchr(owner,'/');size_t m=leaf?(size_t)(leaf-owner):strlen(owner);
    unsigned char bytes[16];bool parsed=vr_agent_uuid_parse(owner,m,bytes);
    if(!parsed)return native;
    char id[37];if(m!=36U)return false;memcpy(id,owner,m);id[m]=0;
    return equal_uuid(id,task)&&(native||leaf!=NULL);
}
static bool timeline(const char *source,char output[KEY_MAX+1]){
    static const char suffix[]="/subtitle.srt";size_t n=strlen(source),m=sizeof(suffix)-1U;
    if(n<m||memcmp(source+n-m,suffix,m))return false;
    int k=snprintf(output,KEY_MAX+1,"%.*s/segments.json",(int)(n-m),source);return k>0&&k<=KEY_MAX;
}
static vr_bili_subtitle_enqueue_result enqueue(vr_db_transaction *tx,const char *m,const vr_bili_subtitle_enqueue_item *item,
    const atomic_bool *cancel,vr_db_result **r,vr_error *e){
    char generation[16];(void)snprintf(generation,sizeof(generation),"%" PRId32,item->generation);
    const char *p[]={item->task,item->workflow,item->stage_job,item->lease_token,item->original_publish_job,generation};
    /* Only the same tx just-confirmed original direct intent and Python
     * receipt can authorize optional enqueue before stage/cleanup settlement. */
    if(!q(tx,"SELECT p.aid,p.bvid,p.response_json->>'parts' FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
       " JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=t.id JOIN publish_jobs p ON p.task_id=t.id"
       " JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text"
       " WHERE t.id=$1::uuid AND t.runtime_owner='rust' AND t.status='publishing' AND t.stopped_status IS NULL"
       " AND w.id=$2::uuid AND w.generation=$6::integer AND w.state='running' AND w.current_stage='publish'"
       " AND j.id=$3::uuid AND j.generation=$6::integer AND j.stage='publish' AND j.state='running' AND j.lease_token=$4::uuid"
       " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp()"
       " AND p.id=$5::uuid AND " VR_BILI_DIRECT_SCOPE " AND p.platform::text='bilibili' AND p.state='published'"
       " AND p.xmin::text=(txid_current()%4294967296)::text AND p.id::text=w.configuration->'bilibili_direct_v1'->>'publish_job_id'"
       " AND p.response_json->'native_bilibili'='true'::jsonb AND p.response_json->'confirmed'='true'::jsonb"
       " AND p.response_json->>'aid'=p.aid AND p.response_json->>'bvid'=p.bvid AND p.external_id=p.bvid"
       " AND jsonb_typeof(p.response_json->'parts')='number' AND p.response_json->>'parts' IN ('1','2')"
       " AND i.runtime_engine='python' AND i.status='completed' AND i.xmin::text=(txid_current()%4294967296)::text AND i.result_json=p.response_json",
       6,p,r,e)||!one(*r))return VR_BILI_SUBTITLE_HELD;
    char a[32],bv[33],parts[4];int64_t parsed;
    if(!copy(*r,0,a,sizeof(a),false)||!aid(a,&parsed)||!copy(*r,1,bv,sizeof(bv),false)||!bvid(bv)||
       !copy(*r,2,parts,sizeof(parts),false)||(strcmp(parts,"1")&&strcmp(parts,"2")))return VR_BILI_SUBTITLE_HELD;
    if(!q(tx,"SELECT COALESCE((SELECT (value_json->>'subtitle_sync_enabled')::boolean=false FROM app_settings WHERE key='bilibili.publish'),false)"
       " OR COALESCE((SELECT (value_json->>'enabled')::boolean=false FROM app_settings WHERE key='bilibili.subtitle_sync.'||$1::text),false)",
       1,&item->stage_job,r,e)||!one(*r))return VR_BILI_SUBTITLE_HELD;
    if(col(*r,0,"t"))return VR_BILI_SUBTITLE_SKIPPED;if(!col(*r,0,"f"))return VR_BILI_SUBTITLE_HELD;
    if(!q(tx,"SELECT result->'no_speech'='true'::jsonb,CASE WHEN jsonb_typeof(result->'srt_key')='string' THEN result->>'srt_key' END"
       " FROM vr2_jobs WHERE workflow_id=$1::uuid AND task_id=$2::uuid AND stage='subtitle' AND state='succeeded' ORDER BY finished_at DESC LIMIT 1",
       2,(const char *const[]){item->workflow,item->task},r,e))return VR_BILI_SUBTITLE_HELD;
    if(col(*r,0,"t"))return VR_BILI_SUBTITLE_SKIPPED;
    char pinned[KEY_MAX+1]={0};
    if(one(*r)&&!copy(*r,1,pinned,sizeof(pinned),true))return VR_BILI_SUBTITLE_HELD;
    if(!q(tx,"SELECT a.storage_key FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
       " WHERE a.task_id=$1::uuid AND a.kind::text='subtitle_srt' AND ($2::text IS NULL OR a.storage_key=$2::text)"
       " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF o",2,(const char *const[]){item->task,*pinned?pinned:NULL},r,e))return VR_BILI_SUBTITLE_HELD;
    if(!vr_db_result_rows(*r))return VR_BILI_SUBTITLE_SKIPPED;
    char source[KEY_MAX+1],linked[KEY_MAX+1];if(!copy(*r,0,source,sizeof(source),false)||!key_owned(item->task,source)||!active(cancel))return VR_BILI_SUBTITLE_HELD;
    const char *v[]={item->stage_job,item->task,item->workflow,source,a,bv,parts};
    if(!q(tx,"UPDATE operation_inbox SET bili_sync_source_key=$4::text,bili_sync_aid=$5::bigint,bili_sync_bvid=$6::text,bili_sync_parts=$7::smallint,"
       " bili_sync_state='pending',bili_sync_created_at=now(),bili_sync_next_attempt_at=now()+interval '120 seconds',"
       " bili_sync_reference_deadline=now()+interval '7 days',updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid AND workflow_id=$3::uuid"
       " AND stage='publish' AND runtime_engine='rust-v2' AND bili_sync_state IS NULL",7,v,r,e))return VR_BILI_SUBTITLE_HELD;
    unsigned long changed=0;if(!vr_db_result_affected_rows(*r,&changed)||changed>1U)return VR_BILI_SUBTITLE_HELD;
    if(!changed)return VR_BILI_SUBTITLE_SKIPPED;
    if(!command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1,'bilibili_subtitle',$2::uuid,'native_srt') ON CONFLICT DO NOTHING",
       2,(const char *const[]){source,item->stage_job},r,e))return VR_BILI_SUBTITLE_HELD;
    if(timeline(source,linked)){
        if(!q(tx,"SELECT o.storage_key FROM storage_objects o JOIN assets a ON a.storage_key=o.storage_key WHERE o.storage_key=$1::text"
           " AND a.task_id=$2::uuid AND a.kind::text='segments_json' AND o.state='live' FOR UPDATE OF o LIMIT 1",
           2,(const char *const[]){linked,item->task},r,e))return VR_BILI_SUBTITLE_HELD;
        if(one(*r)&&!command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1,'bilibili_subtitle',$2::uuid,'native_srt') ON CONFLICT DO NOTHING",
           2,(const char *const[]){linked,item->stage_job},r,e))return VR_BILI_SUBTITLE_HELD;
    }
    return active(cancel)&&marker(tx,m,r,e)?VR_BILI_SUBTITLE_ENQUEUED:VR_BILI_SUBTITLE_HELD;
}
vr_bili_subtitle_enqueue_result vr_bili_subtitle_enqueue_optional_draft(vr_db_transaction *tx,const char *m,
    const vr_bili_subtitle_enqueue_item *item,const atomic_bool *cancel,vr_error *e){
    if(!vr_bili_subtitle_enqueue_ready_draft(m)||!tx||!item||!uuid(item->task)||!uuid(item->workflow)||!uuid(item->stage_job)||!uuid(item->lease_token)||
       !uuid(item->original_publish_job)||!active(cancel))return VR_BILI_SUBTITLE_HELD;
#ifdef VR_BILI_PRODUCTION_WORKER
    if(strcmp(m,item->lease_token))return VR_BILI_SUBTITLE_HELD;
#endif
    const char *env=getenv("VIDEOROLL_V2_BILIBILI_SUBTITLES");if(env&&(!strcmp(env,"false")||!strcmp(env,"0")))return VR_BILI_SUBTITLE_SKIPPED;
    vr_db_result *r=NULL;vr_bili_subtitle_enqueue_result out=VR_BILI_SUBTITLE_HELD;
    if(!marker(tx,m,&r,e)||!command(tx,"SAVEPOINT bili_subtitle_optional",0,NULL,&r,e))goto done;
    out=enqueue(tx,m,item,cancel,&r,e);
    if(out==VR_BILI_SUBTITLE_HELD){
        if(!command(tx,"ROLLBACK TO SAVEPOINT bili_subtitle_optional",0,NULL,&r,e)){out=VR_BILI_SUBTITLE_HELD;goto done;}
        out=VR_BILI_SUBTITLE_DEFERRED;
    }
    if(!command(tx,"RELEASE SAVEPOINT bili_subtitle_optional",0,NULL,&r,e))out=VR_BILI_SUBTITLE_HELD;
done:
    vr_db_result_free(r);if(out==VR_BILI_SUBTITLE_HELD||out==VR_BILI_SUBTITLE_DEFERRED)
        hold(e,"Bilibili optional subtitle enqueue held or deferred");else vr_error_clear(e);
    return out;
}

typedef struct{
    char task[37],workflow[37],stage[37],original[37],source[KEY_MAX+1],source_sha[65],timeline[KEY_MAX+1],timeline_sha[65],bv[33],account[37],binding[65];
    int64_t aid;unsigned parts,attempts;
} claim;
static bool capture(vr_db_transaction *tx,const char *stage,const char *lease,const char *state,claim *p,vr_db_result **r,vr_error *e){
    const char *v[]={stage,lease,state};
    if(!q(tx,"SELECT s.task_id::text,s.workflow_id::text,p.id::text,s.source_key,o.checksum_sha256,s.bvid,s.aid::text,s.expected_parts::text,"
       " s.attempts::text,p.account_id::text,j.result->'publication_binding'->>'credential_sha256'"
       " FROM vr2_bilibili_subtitle_syncs s JOIN vr2_jobs j ON j.id=s.publish_job_id AND j.task_id=s.task_id AND j.workflow_id=s.workflow_id"
       " JOIN vr2_workflows w ON w.id=s.workflow_id AND w.task_id=s.task_id JOIN tasks t ON t.id=s.task_id"
       " JOIN publish_jobs p ON p.id::text=w.configuration->'bilibili_direct_v1'->>'publish_job_id' AND p.task_id=s.task_id"
       " JOIN storage_objects o ON o.storage_key=s.source_key AND o.state='live'"
       " WHERE s.publish_job_id=$1::uuid AND s.lease_token=$2::uuid AND s.state=$3::text AND isfinite(s.lease_until) AND s.lease_until>clock_timestamp()"
       " AND t.runtime_owner='rust' AND j.stage='publish' AND j.state='succeeded' AND j.result->'native_bilibili'='true'::jsonb"
       " AND j.result->'confirmed'='true'::jsonb AND j.result->>'bvid'=s.bvid AND j.result->>'aid'=s.aid::text AND j.result->>'parts'=s.expected_parts::text"
       " AND p.platform::text='bilibili' AND p.batch_id IS NULL AND p.state='published' AND p.bvid=s.bvid AND p.aid=s.aid::text"
       " AND j.result->'publication_binding'->>'account_id' IS NOT DISTINCT FROM p.account_id::text"
       " AND (s.source_checksum IS NULL OR s.source_checksum=o.checksum_sha256) AND o.size_bytes BETWEEN 1 AND 12582912"
       " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=s.task_id AND a.storage_key=s.source_key AND a.kind='subtitle_srt'"
       " AND (a.sha256 IS NULL OR a.sha256='' OR lower(a.sha256)=o.checksum_sha256) AND (a.size_bytes IS NULL OR a.size_bytes=o.size_bytes))"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=s.source_key AND r.owner_type='bilibili_subtitle' AND r.owner_id=s.publish_job_id AND r.role='native_srt')"
       " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends a WHERE a.publish_job_id=s.publish_job_id AND"
       " (a.state IN ('queued','uploading','uploaded','submitting') OR (a.state='published' AND s.expected_parts=1)))",
       3,v,r,e)||!one(*r))return false;
    char av[32],pv[4],attempt[16];memset(p,0,sizeof(*p));memcpy(p->stage,stage,37U);
    if(!copy(*r,0,p->task,sizeof(p->task),false)||!copy(*r,1,p->workflow,sizeof(p->workflow),false)||
       !copy(*r,2,p->original,sizeof(p->original),false)||!copy(*r,3,p->source,sizeof(p->source),false)||
       !copy(*r,4,p->source_sha,sizeof(p->source_sha),false)||!digest(p->source_sha)||!copy(*r,5,p->bv,sizeof(p->bv),false)||!bvid(p->bv)||
       !copy(*r,6,av,sizeof(av),false)||!aid(av,&p->aid)||!copy(*r,7,pv,sizeof(pv),false)||(strcmp(pv,"1")&&strcmp(pv,"2"))||
       !copy(*r,8,attempt,sizeof(attempt),false)||!copy(*r,9,p->account,sizeof(p->account),true)||
       !copy(*r,10,p->binding,sizeof(p->binding),false)||!digest(p->binding)||!key_owned(p->task,p->source)||
       !timeline(p->source,p->timeline))return false;
    p->parts=(unsigned)(pv[0]-'0');unsigned long a=strtoul(attempt,NULL,10);if(!a||a>32U)return false;p->attempts=(unsigned)a;
    /* Source/timeline identities must both be exact and held by this
     * sync; no inferred legacy structured content, no bytes read here. */
    if(!q(tx,"SELECT o.checksum_sha256 FROM storage_objects o JOIN assets a ON a.storage_key=o.storage_key"
       " WHERE o.storage_key=$1::text AND o.state='live' AND o.size_bytes BETWEEN 1 AND 33554432"
       " AND a.task_id=$2::uuid AND a.kind='segments_json' AND a.sha256=o.checksum_sha256 AND a.size_bytes=o.size_bytes"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=o.storage_key AND r.owner_type='bilibili_subtitle' AND r.owner_id=$3::uuid AND r.role='native_srt')"
       " LIMIT 1",3,(const char *const[]){p->timeline,p->task,stage},r,e)||!one(*r)||
       !copy(*r,0,p->timeline_sha,sizeof(p->timeline_sha),false)||!digest(p->timeline_sha))return false;
    return true;
}
static vr_bili_subtitle_claim_view view(claim *p){
    return(vr_bili_subtitle_claim_view){p->task,p->workflow,p->stage,p->original,p->source,p->source_sha,p->timeline,p->timeline_sha,
       p->bv,*p->account?p->account:NULL,p->binding,p->aid,p->parts};
}
static bool same_claim(vr_db_transaction *tx,const claim *p,const char *lease,const char *state,vr_db_result **r,vr_error *e){
    claim now;return capture(tx,p->stage,lease,state,&now,r,e)&&!memcmp(&now,p,sizeof(now));
}
static bool usable_location(const char *s){
    if(!s||!*s||strnlen(s,4096U)>=4096U)return false;
    /* No arbitrary credential/query/fragment return. Conservative known
     * relative CDN object path; actual creator adapter qualification held. */
    const char *path=NULL;
    if(!strncmp(s,"/bfs/subtitle/",14))path=s;
    else if(!strncmp(s,"https://",8)){const char *slash=strchr(s+8,'/');if(!slash)return false;
        static const char *domains[]={"i0.hdslb.com","i1.hdslb.com","i2.hdslb.com","i0.biliimg.com","i1.biliimg.com","i2.biliimg.com"};
        bool host=false;for(size_t i=0;i<sizeof(domains)/sizeof(*domains);i++)if(strlen(domains[i])==(size_t)(slash-s-8)&&!memcmp(s+8,domains[i],strlen(domains[i])))host=true;
        if(!host||strncmp(slash,"/bfs/subtitle/",14))return false;path=slash;
    }else return false;
    if(!path||!path[14]||strstr(path,".."))return false;
    for(const unsigned char *p=(const unsigned char*)path;*p;p++)if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||
       (*p>='0'&&*p<='9')||*p=='/'||*p=='-'||*p=='_'||*p=='.'))return false;
    return true;
}
static bool track_valid(const claim *p,const vr_bili_subtitle_track *t){
    return t->cid>0&&t->part<p->parts&&t->language[2]==0&&(!strcmp(t->language,"zh")||!strcmp(t->language,"en"))&&
       t->track_sha256[64]==0&&digest(t->track_sha256);
}
static bool track_keys(const claim *p,const vr_bili_subtitle_track *t,char key[128],char legacy[128],char prefix[64],char cid[32]){
    int a=snprintf(cid,32,"%" PRId64,t->cid),b=snprintf(key,128,"%s:%s:%s",cid,t->language,t->track_sha256),
        c=snprintf(legacy,128,"%s:zh:%s",cid,p->source_sha),d=snprintf(prefix,64,"%s:%s:",cid,t->language);
    return a>0&&a<32&&b>0&&b<128&&c>0&&c<128&&d>0&&d<64;
}
static bool renew( vr_db_pool *db,const char *m,const claim *p,const char *lease,const char *key,const char *legacy,
    const char *prefix,bool chinese,const atomic_bool *cancel,bool *already,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;*already=false;
    if(!start(db,m,cancel,&tx,&r,e)||!same_claim(tx,p,lease,"running",&r,e)||
       !q(tx,"SELECT submitted ? $3::text OR ($6::boolean AND submitted ? $4::text),"
          " EXISTS(SELECT 1 FROM jsonb_object_keys(submitted) AS keys(k) WHERE left(k,length($5::text))=$5::text)"
          " FROM vr2_bilibili_subtitle_syncs WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='running'"
          " AND jsonb_typeof(submitted)='object' FOR UPDATE",6,
          (const char *const[]){p->stage,lease,key,legacy,prefix,chinese?"true":"false"},&r,e)||!one(r))goto done;
    if(col(r,0,"t")){*already=true;ok=true;goto done;}
    if(!col(r,0,"f")||!col(r,1,"f"))goto done; /* changed content, explicit manual hold */
    if(!change(tx,"UPDATE vr2_bilibili_subtitle_syncs SET source_checksum=$3::text,lease_until=now()+interval '5 minutes'"
       " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='running' AND lease_until>clock_timestamp()",
       3,(const char *const[]){p->stage,lease,p->source_sha},&r,e)||!active(cancel)||!marker(tx,m,&r,e))goto done;
    ok=commit(&tx,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool mark( vr_db_pool *db,const char *m,const claim *p,const char *lease,const vr_bili_subtitle_track *t,const char *cid,
    const char *key,const char *legacy,const char *prefix,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!start(db,m,cancel,&tx,&r,e)||!same_claim(tx,p,lease,"running",&r,e))goto done;
    /* Recheck duplicate/change predicates at the irreversible boundary. */
    if(!change(tx,"UPDATE vr2_bilibili_subtitle_syncs SET state='submitting',inflight_cid=$3::bigint,inflight_lan=$4::text,"
       " inflight_checksum=$5::text,lease_until=now()+interval '5 minutes',updated_at=now()"
       " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='running' AND lease_until>clock_timestamp()"
       " AND source_checksum=$6::text AND jsonb_typeof(submitted)='object' AND NOT submitted ? $7::text"
       " AND NOT ($4::text='zh' AND submitted ? $8::text) AND NOT EXISTS(SELECT 1 FROM jsonb_object_keys(submitted) AS keys(k) WHERE left(k,length($9::text))=$9::text)",
       9,(const char *const[]){p->stage,lease,cid,t->language,t->track_sha256,p->source_sha,key,legacy,prefix},&r,e)||
       !marker(tx,m,&r,e)||!active(cancel))goto done;
    ok=commit(&tx,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool marked_current(vr_db_pool *db,const char *m,const claim *p,const char *lease,const vr_bili_subtitle_track *t,
    const char *cid,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool ok=start(db,m,cancel,&tx,&r,e)&&same_claim(tx,p,lease,"submitting",&r,e)&&
       q(tx,"SELECT EXISTS(SELECT 1 FROM vr2_bilibili_subtitle_syncs WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='submitting'"
         " AND source_checksum=$3::text AND inflight_cid=$4::bigint AND inflight_lan=$5::text AND inflight_checksum=$6::text)",
         6,(const char *const[]){p->stage,lease,p->source_sha,cid,t->language,t->track_sha256},&r,e)&&col(r,0,"t")&&active(cancel);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool settle(vr_db_pool *db,const char *m,const claim *p,const char *lease,const vr_bili_subtitle_track *t,
    const char *cid,const char *key,const char *location,bool confirmed,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!start(db,m,cancel,&tx,&r,e)||!same_claim(tx,p,lease,"submitting",&r,e))goto done;
    const char *v[]={p->stage,lease,cid,t->language,t->track_sha256,p->source_sha,key,location};
    if(confirmed){
        if(!change(tx,"UPDATE vr2_bilibili_subtitle_syncs SET state='running',inflight_cid=NULL,inflight_lan=NULL,inflight_checksum=NULL,"
           " submitted=jsonb_set(submitted,ARRAY[$7::text],jsonb_build_object('cid',$3::bigint,'lan',$4::text,'location',$8::text,'sha256',$5::text),true),updated_at=now()"
           " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='submitting' AND inflight_cid=$3::bigint AND inflight_lan=$4::text"
           " AND inflight_checksum=$5::text AND source_checksum=$6::text AND NOT submitted ? $7::text",8,v,&r,e))goto done;
    }else{
        if(!change(tx,"UPDATE vr2_bilibili_subtitle_syncs SET state='unknown',last_error='Bilibili subtitle draft outcome uncertain; verify platform before retry',"
           " lease_token=NULL,lease_until=NULL,updated_at=now() WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='submitting'"
           " AND inflight_cid=$3::bigint AND inflight_lan=$4::text AND inflight_checksum=$5::text AND source_checksum=$6::text",6,v,&r,e))goto done;
    }
    if(!marker(tx,m,&r,e)||!active(cancel))goto done;ok=commit(&tx,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool retry_before(vr_db_pool *db,const char *m,const claim *p,const char *lease,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!start(db,m,cancel,&tx,&r,e)||!same_claim(tx,p,lease,"running",&r,e))goto done;
    unsigned exponent=p->attempts>6U?5U:p->attempts-1U,next=60U*(1U<<exponent);if(next>1800U)next=1800U;
    bool failed=p->attempts>=8U;char delay[16];(void)snprintf(delay,sizeof(delay),"%u",next);
    if(!change(tx,"UPDATE vr2_bilibili_subtitle_syncs SET state=$3::text,last_error='Bilibili subtitle preparation unavailable',"
       " next_attempt_at=now()+($4::bigint*interval '1 second'),lease_token=NULL,lease_until=NULL,inflight_cid=NULL,inflight_lan=NULL,inflight_checksum=NULL,updated_at=now()"
       " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='running'",4,
       (const char *const[]){p->stage,lease,failed?"failed":"retry",delay},&r,e))goto done;
    if(failed&&!command(tx,"DELETE FROM storage_object_refs WHERE owner_type='bilibili_subtitle' AND owner_id=$1::uuid AND role='native_srt'",1,(const char *const[]){p->stage},&r,e))goto done;
    if(!marker(tx,m,&r,e)||!active(cancel))goto done;ok=commit(&tx,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool reverify(const vr_bili_subtitle_track_operator *op,const vr_bili_subtitle_claim_view *v,const claim *p,
    const vr_bili_subtitle_track *t,const atomic_bool *cancel,vr_error *e){
    vr_bili_subtitle_track now={0};
    return active(cancel)&&op->verify_track(op->context,v,&now,cancel,e)&&track_valid(p,&now)&&
       now.part==t->part&&now.cid==t->cid&&!strcmp(now.language,t->language)&&!strcmp(now.track_sha256,t->track_sha256)&&active(cancel);
}
static vr_bili_subtitle_track_result track_result(vr_bili_subtitle_track_result result,vr_error *e){
    if(result==VR_BILI_TRACK_ALREADY||result==VR_BILI_TRACK_ACKED)vr_error_clear(e);
    else hold(e,result==VR_BILI_TRACK_RETRY_BEFORE_MARKER?"Bilibili subtitle preparation retry or exhaustion recorded":
       result==VR_BILI_TRACK_UNKNOWN_SETTLED||result==VR_BILI_TRACK_UNKNOWN_RETAINED?"Bilibili subtitle draft outcome uncertain; never replay":
       "Bilibili subtitle track proof not qualified");
    return result;
}
vr_bili_subtitle_track_result vr_bili_subtitle_run_track_draft(vr_db_pool *db,const vr_config *cfg,const char *m,
    const char *stage,const char *lease,const vr_bili_subtitle_track_operator *op,const atomic_bool *cancel,vr_error *e){
    if(!private_scope(m)||!db||!cfg||!cfg->native_bilibili_allowed||!cfg->native_bilibili_subtitles||
       (cfg->native_bilibili_api_base&&strcmp(cfg->native_bilibili_api_base,"https://api.bilibili.com")&&strcmp(cfg->native_bilibili_api_base,"https://api.bilibili.com/"))||!uuid(stage)||!uuid(lease)||!op||!op->exclusive_owner||!op->verify_track||!op->upload_track||!op->pre_save||!active(cancel))return track_result(VR_BILI_TRACK_HELD,e);
    const char *env=getenv("VIDEOROLL_V2_BILIBILI_SUBTITLES");if(env&&(!strcmp(env,"false")||!strcmp(env,"0")))return track_result(VR_BILI_TRACK_HELD,e);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;claim p;vr_bili_subtitle_track t={0};char location[4096]={0};
    bool captured=start(db,m,cancel,&tx,&r,e)&&capture(tx,stage,lease,"running",&p,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!captured)return track_result(VR_BILI_TRACK_HELD,e);
    vr_bili_subtitle_claim_view v=view(&p);
    if(!op->exclusive_owner(op->context,&v,lease,cancel,e)||!op->verify_track(op->context,&v,&t,cancel,e)||!track_valid(&p,&t)||!active(cancel))return track_result(VR_BILI_TRACK_HELD,e);
    if(t.part>0U&&!strcmp(t.language,"en"))return track_result(VR_BILI_TRACK_ALREADY,e);
    char key[128],legacy[128],prefix[64],cid[32];bool already=false;
    if(!track_keys(&p,&t,key,legacy,prefix,cid)||!renew(db,m,&p,lease,key,legacy,prefix,!strcmp(t.language,"zh"),cancel,&already,e))return track_result(VR_BILI_TRACK_HELD,e);
    if(already)return track_result(VR_BILI_TRACK_ALREADY,e);
    if(!op->exclusive_owner(op->context,&v,lease,cancel,e)||!reverify(op,&v,&p,&t,cancel,e))return track_result(VR_BILI_TRACK_HELD,e);
    if(!op->upload_track(op->context,&v,&t,location,cancel,e)||!usable_location(location)||!active(cancel))
        return track_result(op->exclusive_owner(op->context,&v,lease,cancel,e)&&retry_before(db,m,&p,lease,cancel,e)?VR_BILI_TRACK_RETRY_BEFORE_MARKER:VR_BILI_TRACK_HELD,e);
    /* From marker attempt onward no retry, including uncertain commit. */
    if(!op->exclusive_owner(op->context,&v,lease,cancel,e)||!mark(db,m,&p,lease,&t,cid,key,legacy,prefix,cancel,e))return track_result(VR_BILI_TRACK_UNKNOWN_RETAINED,e);
    bool confirmed=op->exclusive_owner(op->context,&v,lease,cancel,e)&&marked_current(db,m,&p,lease,&t,cid,cancel,e)&&reverify(op,&v,&p,&t,cancel,e)&&
       op->exclusive_owner(op->context,&v,lease,cancel,e)&&marked_current(db,m,&p,lease,&t,cid,cancel,e)&&op->pre_save(op->context,&v,&t,location,cancel,e);
    if(!op->exclusive_owner(op->context,&v,lease,cancel,e)||!settle(db,m,&p,lease,&t,cid,key,location,confirmed,cancel,e))return track_result(VR_BILI_TRACK_UNKNOWN_RETAINED,e);
    return track_result(confirmed?VR_BILI_TRACK_ACKED:VR_BILI_TRACK_UNKNOWN_SETTLED,e);
}
