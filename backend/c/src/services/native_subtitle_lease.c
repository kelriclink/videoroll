#define _POSIX_C_SOURCE 200809L
#include "videoroll/native_subtitle_lease.h"
#include "videoroll/storage.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static bool uuid_text(const char *s) {
    if (!s || strlen(s)!=36U) return false;
    for (size_t i=0;i<36U;++i) {
        if (i==8U||i==13U||i==18U||i==23U) { if (s[i]!='-') return false; }
        else if (!strchr("0123456789abcdefABCDEF",s[i])) return false;
    }
    return true;
}
static bool parse_integer(const char *s,int64_t *out) {
    if (!s || !*s) return false;
    const char *p=s;
    if (*p=='+'||*p=='-') ++p;
    if (!*p) return false;
    for (;*p;++p) if (*p<'0'||*p>'9') return false;
    char *end=NULL; errno=0; intmax_t n=strtoimax(s,&end,10);
    if (errno||!end||*end||n<INT64_MIN||n>INT64_MAX) return false;
    *out=(int64_t)n;return true;
}
static unsigned stage_limit(void) {
    int64_t n=3;
    if (!parse_integer(getenv("VIDEOROLL_V2_SUBTITLE_SLOTS"),&n)) n=3;
    return (unsigned)(n<1?1:n>32?32:n);
}
static const char *read_identity(const char *path,char *buf,size_t cap) {
    FILE *f=fopen(path,"r");
    if (!f) return NULL;
    bool ok=fgets(buf,(int)cap,f)!=NULL;
    if (!ok || (!strchr(buf,'\n')&&!feof(f))) { fclose(f);return NULL; }
    fclose(f);
    char *p=buf;
    while (*p&&isspace((unsigned char)*p)) ++p;
    size_t n=strlen(p);
    while(n&&isspace((unsigned char)p[n-1U])) --n;
    memmove(buf,p,n);buf[n]='\0';return buf;
}
static bool one_bool(vr_db_transaction *tx,const char *sql,bool *v,vr_error *error) {
    vr_db_result *r=NULL;
    if (!vr_db_transaction_query(tx,sql,0,NULL,&r,error)) return false;
    const char *s=vr_db_result_value(r,0,0,NULL);
    bool valid=s&&(!strcmp(s,"t")||!strcmp(s,"f"));
    if (valid) *v=!strcmp(s,"t");
    vr_db_result_free(r);
    if (!valid) vr_error_set(error,VR_ERROR_INTERNAL,"invalid native subtitle admission state");
    return valid;
}
/* Rust scheduler.rs::claim_scoped, stage restricted to subtitle in an
 * explicitly supplied task/workflow. Mixed parallel workflows are deferred
 * rather than changing the original cross-stage priority ordering. */
bool vr_native_subtitle_claim(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_native_subtitle_lease *lease,bool *claimed,vr_error *error) {
    static const char sql[]=
        "WITH next AS (SELECT j.id,j.state AS prior_state,j.lease_until AS prior_lease_until"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.stage='subtitle'"
        " AND w.task_id=j.task_id AND w.state='running' AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status"
        " AND w.current_stage=j.stage AND w.generation=j.generation AND j.attempts<j.max_attempts"
        " AND NOT COALESCE(w.configuration->'parallel_echo'='true'::jsonb,false)"
        " AND NOT COALESCE(w.configuration->'parallel_youdub'='true'::jsonb,false)"
        " AND ((j.state='pending' AND j.available_at<=now()) OR"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))"
        " AND (SELECT count(*) FROM vr2_jobs x JOIN vr2_workflows f ON f.id=x.workflow_id"
        " JOIN tasks owner ON owner.id=x.task_id WHERE x.stage='subtitle' AND x.id<>j.id"
        " AND x.state='running' AND x.lease_until>clock_timestamp() AND f.state='running'"
        " AND f.generation=x.generation AND f.current_stage=x.stage AND owner.runtime_owner='rust'"
        " AND owner.status<>'canceled'::task_status)<$4::bigint"
        " ORDER BY t.priority DESC,j.available_at,j.created_at,j.id FOR UPDATE OF j SKIP LOCKED LIMIT 1),"
        " claimed AS (UPDATE vr2_jobs j SET state='running',lease_token=gen_random_uuid(),"
        " lease_until=clock_timestamp()+($3::bigint*interval '1 second'),attempts=j.attempts+1,"
        " started_at=COALESCE(j.started_at,now()),updated_at=now() FROM next WHERE j.id=next.id"
        " RETURNING j.id,j.workflow_id,j.task_id,j.lease_token,j.attempts,j.max_attempts,j.generation,j.operation_key,"
        " next.prior_state,next.prior_lease_until),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object('stage','subtitle',"
        " 'attempts',attempts,'previous_state',prior_state,'previous_lease_until',prior_lease_until,"
        " 'lease_token',lease_token,'boot_id',$5::text,'host',$6::text) FROM claimed RETURNING job_id)"
        " SELECT id::text,workflow_id::text,task_id::text,lease_token::text,attempts::text,"
        " max_attempts::text,generation::text,operation_key FROM claimed";
    if (lease) memset(lease,0,sizeof(*lease));
    if (claimed) *claimed=false;
    if (!db||!uuid_text(task)||!uuid_text(workflow)||seconds<30U||seconds>3600U||!lease||!claimed||!error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native subtitle claim arguments");return false;
    }
    /* Echo starting can require an external readiness transition even for
     * a subtitle claim. No external checks are part of this primitive. */
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    vr_error_clear(error);
    if (backend&&!strcmp(backend,"index-echo")) return true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool allowed=false,paused=false,okay=false;
    if (!vr_db_transaction_begin(db,&tx,error)) return false;
    if (!one_bool(tx,"SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",&allowed,error)) goto done;
    if (!allowed) goto commit;
    if (!one_bool(tx,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)",&paused,error)) goto done;
    if (paused) goto commit;
    char interval[16],slots[16],boot[64],host[256];
    snprintf(interval,sizeof(interval),"%u",seconds);snprintf(slots,sizeof(slots),"%u",stage_limit());
    if (!vr_db_transaction_query(tx,sql,6,(const char *const[]){task,workflow,interval,slots,
        read_identity("/proc/sys/kernel/random/boot_id",boot,sizeof(boot)),
        read_identity("/etc/hostname",host,sizeof(host))},&r,error)) goto done;
    if (vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_rows(r)>1U||vr_db_result_columns(r)!=8U) goto invalid;
    if (vr_db_result_rows(r)==1U) {
        char *ids[]={lease->job_id,lease->workflow_id,lease->task_id,lease->lease_token};
        int32_t *nums[]={&lease->attempts,&lease->max_attempts,&lease->generation};
        for (size_t i=0;i<4U;++i) {
            const char *v=vr_db_result_value(r,0,i,NULL);
            if (!uuid_text(v)) goto invalid;
            memcpy(ids[i],v,37U);
        }
        for (size_t i=0;i<3U;++i) {
            int64_t n;
            if (!parse_integer(vr_db_result_value(r,0,i+4U,NULL),&n)||n<1||n>INT32_MAX) goto invalid;
            *nums[i]=(int32_t)n;
        }
        size_t key_length=0;
        const char *key=vr_db_result_value(r,0,7U,&key_length);
        if (!key||key_length>=sizeof(lease->operation_key)) goto invalid;
        memcpy(lease->operation_key,key,key_length);
        lease->operation_key[key_length]='\0';
        *claimed=true;
    }
    vr_db_result_free(r);r=NULL;
commit:
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid claimed subtitle lease");
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if (!okay) {memset(lease,0,sizeof(*lease));*claimed=false;}
    return okay;
}
/* Two separate statements deliberately mirror Rust heartbeat: extending the
 * durable native lease is committed even if the legacy mirror update fails. */
bool vr_native_subtitle_heartbeat(vr_db_pool *db,const char *job,const char *token,
    unsigned seconds,bool *held,vr_error *error) {
    static const char heartbeat[]=
        "UPDATE vr2_jobs j SET lease_until=clock_timestamp()+($3::bigint*interval '1 second'),updated_at=now()"
        " WHERE j.id=$1::uuid AND j.lease_token=$2::uuid AND j.state='running' AND j.stage='subtitle'"
        " AND j.lease_until>clock_timestamp() AND EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
        " WHERE w.id=j.workflow_id AND w.task_id=j.task_id AND w.state='running' AND w.current_stage=j.stage"
        " AND w.generation=j.generation AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status)";
    static const char mirror[]=
        "UPDATE subtitle_jobs s SET lease_until=j.lease_until,heartbeat_at=now()"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE s.id=j.id AND s.operation_key=j.operation_key AND s.lease_owner=$2::text"
        " AND j.id=$1::uuid AND j.lease_token=$2::uuid AND j.state='running' AND w.state='running' AND s.status::text='running'";
    if (held)*held=false;
    if (!db||!uuid_text(job)||!uuid_text(token)||seconds<30U||seconds>3600U||!held||!error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native subtitle heartbeat arguments");return false;
    }
    char interval[16];snprintf(interval,sizeof(interval),"%u",seconds);
    vr_db_result *r=NULL;unsigned long n=0;
    if (!vr_db_query_params(db,heartbeat,3,(const char *const[]){job,token,interval},&r,error)) return false;
    bool okay=vr_db_result_affected_rows(r,&n);vr_db_result_free(r);r=NULL;
    if (!okay||n>1UL) {vr_error_set(error,VR_ERROR_INTERNAL,"invalid native subtitle heartbeat row count");return false;}
    if (!n) return true;
    /* PostgreSQL uuid text canonicalizes input, as Rust Uuid::to_string. */
    char lower[37];for(size_t i=0;i<36U;++i)lower[i]=(char)tolower((unsigned char)token[i]);lower[36]='\0';
    if (!vr_db_query_params(db,mirror,2,(const char *const[]){job,lower},&r,error)) return false;
    vr_db_result_free(r);*held=true;vr_error_clear(error);return true;
}

/* Rust media::translation_trace::interrupt: telemetry is independent of
 * stage settlement. Do not require a live native lease; old traces must
 * still close after lease loss. The old token cannot close its successor. */
bool vr_native_subtitle_interrupt_trace(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    uint64_t *changed,vr_error *error) {
    static const char sql[]=
        "UPDATE translation_agent_runs SET status='interrupted',finished_at=now(),updated_at=now(),"
        " error='worker interrupted' WHERE agent_type='subtitle_translation_thinking' AND status='running'"
        " AND checkpoint->>'native_job_id'=$1::uuid::text AND lease_owner=$2::uuid::text"
        " AND task_id=$3::uuid";
    if(changed)*changed=0;
    if(!db||!lease||!changed||!error||
       !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
       !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
       !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
       !uuid_text(lease->job_id)||!uuid_text(lease->lease_token)||!uuid_text(lease->task_id)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native subtitle trace identity");return false;
    }
    vr_db_result *r=NULL;unsigned long n=0;
    if(!vr_db_query_params(db,sql,3,(const char *const[]){lease->job_id,lease->lease_token,lease->task_id},&r,error))return false;
    bool okay=vr_db_result_affected_rows(r,&n);vr_db_result_free(r);
    if(!okay){vr_error_set(error,VR_ERROR_INTERNAL,"invalid native subtitle trace update count");return false;}
    *changed=(uint64_t)n;vr_error_clear(error);return true;
}

#define VR_HISTORICAL_SRT_LIMIT (8U*1024U*1024U)
typedef struct {int fd;struct stat identity;} subtitle_file_guard;
static bool srt_same_inode(const struct stat *a,const struct stat *b) {
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool srt_unchanged(void *context,vr_error *error) {
    subtitle_file_guard *g=context;struct stat now;
    if(fstat(g->fd,&now)==0&&srt_same_inode(&g->identity,&now))return true;
    vr_error_set(error,VR_ERROR_CONFLICT,"historical SRT file changed during verification");return false;
}
static bool srt_identity(const char *root,const char *key,const char *sha,uint64_t bytes,
                         char digest[65],vr_error *error) {
    if(bytes==0U||bytes>VR_HISTORICAL_SRT_LIMIT||!sha||strlen(sha)!=64U||
       strspn(sha,"0123456789abcdefABCDEF")!=64U) {
        vr_error_set(error,VR_ERROR_CONFLICT,"historical SRT exact proof unavailable");return false;
    }
    bool okay=false;uint64_t opened=0,hashed=0,again_size=0;
    int fd=vr_storage_open_file(root,key,&opened,error),again=-1;
    if(fd<0)return false;
    subtitle_file_guard g={.fd=fd};struct stat latest;
    if(opened!=bytes||fstat(fd,&g.identity)!=0||g.identity.st_size<0||
       (uint64_t)g.identity.st_size!=bytes)goto mismatch;
    if(!vr_storage_fd_sha256_controlled(fd,digest,&hashed,srt_unchanged,&g,error))goto done;
    if(hashed!=bytes||strcasecmp(sha,digest)||!srt_unchanged(&g,error))goto mismatch;
    again=vr_storage_open_file(root,key,&again_size,error);
    if(again<0)goto done;
    if(again_size!=bytes||fstat(again,&latest)!=0||!srt_same_inode(&g.identity,&latest))goto mismatch;
    okay=true;goto done;
mismatch:
    vr_error_set(error,VR_ERROR_CONFLICT,"historical SRT checksum or size mismatch");
done:
    if(again>=0)close(again);
    close(fd);return okay;
}
static bool srt_row(vr_db_transaction *tx,const char *sql,int n,const char *const *p,
                    vr_db_result **row,vr_error *error) {
    if(!vr_db_transaction_query(tx,sql,n,p,row,error))return false;
    if(vr_db_result_rows(*row)==1U)return true;
    vr_error_set(error,VR_ERROR_CONFLICT,"historical SRT completion evidence changed or unsupported");return false;
}
static bool srt_command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,
                        bool exact,vr_error *error) {
    vr_db_result *r=NULL;unsigned long affected=0;
    if(!vr_db_transaction_query(tx,sql,n,p,&r,error))return false;
    bool okay=vr_db_result_affected_rows(r,&affected)&&(!exact||affected==1UL);
    vr_db_result_free(r);
    if(!okay)vr_error_set(error,VR_ERROR_CONFLICT,"historical subtitle completion ownership lost");
    return okay;
}
/* Scope is the original legacy SRT reuse result, not newly generated SRT,
 * no-speech, current-workflow checkpoint/resume or parallel dubbing. */
bool vr_native_subtitle_complete_reused_srt(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,const char *prior_job_id,const char *key,vr_error *error) {
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;bool okay=false;
    char canonical[37],prefix[48],gen[16],digest[65],size_text[32];
    if(!db||!root||!lease||!error||!key||!uuid_text(prior_job_id)||
       !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
       !memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
       !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
       !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
       !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))||
       !uuid_text(lease->job_id)||!uuid_text(lease->workflow_id)||!uuid_text(lease->task_id)||
       !uuid_text(lease->lease_token)||lease->generation<1||!vr_storage_key_valid(key,strlen(key))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid historical subtitle completion evidence");return false;
    }
    for(size_t i=0;i<36U;++i)canonical[i]=(char)tolower((unsigned char)lease->task_id[i]);
    canonical[36]='\0';
    snprintf(prefix,sizeof(prefix),"sub/%s/",canonical);
    size_t len=strlen(key);
    if(strncmp(key,prefix,strlen(prefix))||len<strlen(prefix)+4U||strcasecmp(key+len-4U,".srt"))goto unsupported;
    if(getenv("VIDEOROLL_V2_DUBBING_BACKEND")&&
       !strcmp(getenv("VIDEOROLL_V2_DUBBING_BACKEND"),"index-echo"))goto unsupported;
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    const char *p[]={canonical,lease->workflow_id,lease->job_id,lease->lease_token,gen,lease->operation_key,key,prior_job_id};
    if(!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!srt_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
       " AND status NOT IN ('canceled','published','publishing') AND stopped_status IS NULL FOR UPDATE",1,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    /* Replay can occur after render advanced; lock workflow by identity. */
    if(!srt_row(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid AND task_id=$1::uuid"
       " AND generation=$3::integer FOR UPDATE",3,(const char *const[]){canonical,p[1],gen},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT state,result=jsonb_build_object('srt_key',$7::text,'reused',true),lease_token=$4::uuid"
       " FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid"
       " AND generation=$5::integer AND operation_key=$6 AND stage='subtitle' FOR UPDATE",
       7,p,&row,error))goto done;
    const char *state=vr_db_result_value(row,0,0,NULL);
    const char *same=vr_db_result_value(row,0,1,NULL);
    bool replay=state&&!strcmp(state,"succeeded")&&same&&!strcmp(same,"t");
    const char *token_matches=vr_db_result_value(row,0,2,NULL);
    bool running=state&&!strcmp(state,"running")&&token_matches&&!strcmp(token_matches,"t");
    vr_db_result_free(row);row=NULL;
    if(replay) {
        if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE workflow_id=$1::uuid AND task_id=$2::uuid"
          " AND generation=$3::integer AND stage='render' AND operation_key='vr2:'||$1::uuid::text||':render:'||$3::text",
          3,(const char *const[]){p[1],p[0],gen},&row,error))goto done;
        vr_db_result_free(row);row=NULL;okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
    }
    if(!running)goto unsupported;
    /* The row lock may have waited after evaluating the first query.
     * Avoid even reading a file for an already expired claim. */
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",
       6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    /* Raw effective profile parity: invalid platform list is not silently
     * ignored even when auto publishing is disabled; any effective auto-dub
     * or special branch is deferred in this bounded implementation. */
    if(!srt_row(tx,"WITH selected AS (SELECT configuration c,COALESCE((SELECT value_json FROM app_settings"
       " WHERE key='subtitle.auto_profile'),'{}'::jsonb) profile FROM vr2_workflows"
       " WHERE id=$1::uuid AND state='running' AND current_stage='subtitle'),"
       " opts AS (SELECT c,profile,COALESCE(c->'auto_publish_platforms',profile->'auto_publish_platforms','[]'::jsonb) platforms FROM selected)"
       " SELECT 1 FROM opts WHERE jsonb_typeof(c)='object'"
       " AND NOT(c ?| ARRAY['selective_retranslate','subtitle_resume_plan','after_render_publish','bilibili_direct_v1',"
       " 'auto_publish_dubbing_job_id','post_publish_p2','source_recovery'])"
       " AND NOT COALESCE(c->'parallel_echo'='true'::jsonb,false) AND NOT COALESCE(c->'parallel_youdub'='true'::jsonb,false)"
       " AND NOT COALESCE(c->'manual_download_only'='true'::jsonb,false)"
       " AND NOT COALESCE(CASE WHEN jsonb_typeof(c#>'{dubbing,enabled}')='boolean' THEN (c#>>'{dubbing,enabled}')::boolean END,"
       " CASE WHEN jsonb_typeof(c->'auto_dub_p2')='boolean' THEN (c->>'auto_dub_p2')::boolean END,"
       " profile->'auto_dub_p2'='true'::jsonb,false)"
       " AND CASE WHEN jsonb_typeof(platforms)='array' THEN jsonb_array_length(platforms)<=4"
       " AND NOT EXISTS(SELECT 1 FROM jsonb_array_elements(platforms) v WHERE v NOT IN"
       " ('\"bilibili\"'::jsonb,'\"douyin\"'::jsonb,'\"xiaohongshu\"'::jsonb,'\"kuaishou\"'::jsonb)) ELSE false END",
       1,(const char *const[]){p[1]},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    /* Exact prior native receipt and its matching historical original
     * subtitle mirror. Current lease mirror must have actually started and
     * pin the latest task video_raw key (no raw media read). */
    if(!srt_row(tx,"SELECT j.id FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
       " JOIN subtitle_jobs s ON s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key"
       " WHERE j.id=$3::uuid AND j.task_id=$1::uuid AND j.stage='subtitle' AND j.state='succeeded'"
       " AND j.generation<$2::integer AND w.task_id=j.task_id AND w.generation=j.generation"
       " AND w.state IN ('succeeded','failed','canceled')"
       " AND j.result->>'srt_key'=$4 AND s.status::text='succeeded' FOR UPDATE OF j,w,s",
       4,(const char *const[]){p[0],gen,p[7],key},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT s.id FROM subtitle_jobs s WHERE s.task_id=$1::uuid AND s.id=$2::uuid"
       " AND s.operation_key=$3 AND s.status::text='running' AND s.lease_owner=$4::uuid::text"
       " AND s.lease_until>clock_timestamp() AND s.request_json#>>'{input,type}'='storage'"
       " AND s.request_json#>>'{input,key}'=(SELECT storage_key FROM assets a WHERE a.task_id=$1::uuid"
       " AND a.kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE) FOR UPDATE",
       4,(const char *const[]){p[0],p[2],p[5],p[3]},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT sha256,size_bytes::text,storage_key FROM assets WHERE task_id=$1::uuid"
       " AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE",1,p,&row,error))goto done;
    const char *sha=vr_db_result_value(row,0,0,NULL),*saved=vr_db_result_value(row,0,2,NULL);
    int64_t bytes=0;char expected[65];
    if(!sha||strlen(sha)!=64U||!saved||strcmp(saved,key)||
       !parse_integer(vr_db_result_value(row,0,1,NULL),&bytes)||bytes<=0||bytes>VR_HISTORICAL_SRT_LIMIT)goto unsupported;
    memcpy(expected,sha,65U);vr_db_result_free(row);row=NULL;
    /* Historical assets may not have a GC registration. If present the
     * object must not be deleting/deleted, and the identity must match. */
    snprintf(size_text,sizeof(size_text),"%" PRId64,bytes);
    if(!vr_db_transaction_query(tx,"SELECT state='live' AND checksum_sha256=lower($2::text)"
       " AND size_bytes=$3::bigint FROM storage_objects WHERE storage_key=$1 FOR UPDATE",
       3,(const char *const[]){key,expected,size_text},&row,error))goto done;
    if(vr_db_result_rows(row)>0U) {
        const char *live=vr_db_result_value(row,0,0,NULL);
        if(!live||strcmp(live,"t"))goto unsupported;
    }
    vr_db_result_free(row);row=NULL;
    /* The prior/asset/registry locks can wait too; do not open a historical
     * file once the current native lease has expired. */
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",
       6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_identity(root,key,expected,(uint64_t)bytes,digest,error))goto done;
    /* Take the exact wall-clock fence after all row/IO waits. */
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",
       6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_command(tx,"UPDATE subtitle_jobs SET status='succeeded',progress=100,error_message=NULL,"
       " request_json=jsonb_set(request_json,'{artifacts}',COALESCE(request_json->'artifacts','{}'::jsonb)||'{}'::jsonb),"
       " lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND operation_key=$3 AND lease_owner=$4::uuid::text"
       " AND status::text='running' AND lease_until>clock_timestamp()",
       4,(const char *const[]){p[2],p[0],p[5],p[3]},true,error)||
       !srt_command(tx,"UPDATE vr2_jobs SET state='succeeded',result=jsonb_build_object('srt_key',$2::text,'reused',true),"
       " last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid"
       " AND lease_token=$3::uuid AND lease_until>clock_timestamp()",3,(const char *const[]){p[2],key,p[3]},true,error)||
       !srt_command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.succeeded',jsonb_build_object('stage','subtitle',"
       " 'result',jsonb_build_object('srt_key',$3::text,'reused',true)))",3,(const char *const[]){p[1],p[2],key},true,error)||
       !srt_command(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'render',$3::integer,'vr2:'||$1::uuid::text||':render:'||$3::text,'{}'::jsonb,5,'rust-v2')"
       " ON CONFLICT(operation_key) DO NOTHING",3,(const char *const[]){p[1],p[0],gen},true,error))goto done;
    /* A pre-existing next job with an unverified payload/result must never
     * be adopted. This narrow scope requires fresh insertion; exact replay
     * of our already committed success uses the read-only branch above. */
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE workflow_id=$1::uuid AND task_id=$2::uuid"
       " AND generation=$3::integer AND stage='render' AND operation_key='vr2:'||$1::uuid::text||':render:'||$3::text"
       " AND state='pending' AND attempts=0 AND max_attempts=5 AND lease_token IS NULL AND lease_until IS NULL FOR UPDATE",
       3,(const char *const[]){p[1],p[0],gen},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_command(tx,"UPDATE vr2_workflows SET current_stage='render',updated_at=now()"
       " WHERE id=$1::uuid AND state='running' AND current_stage='subtitle'",1,(const char *const[]){p[1]},true,error))goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
unsupported:
    vr_error_set(error,VR_ERROR_CONFLICT,"historical SRT completion evidence changed or unsupported");
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);return okay;
}

/* Rust ffmpeg::ensure_task_asset -> commit_task_asset, limited to an
 * already-written canonical SRT of the currently claimed subtitle job.
 * No prepared attempt/private rename and no stage success is implemented. */
bool vr_native_subtitle_register_srt(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,const char *sha256,uint64_t bytes,vr_error *error) {
    if(!db||!root||!lease||!sha256||!error||lease->generation<1||
       !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
       !memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
       !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
       !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
       !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))||
       !uuid_text(lease->job_id)||!uuid_text(lease->workflow_id)||!uuid_text(lease->task_id)||
       !uuid_text(lease->lease_token)||strlen(sha256)!=64U||
       strspn(sha256,"0123456789abcdefABCDEF")!=64U||bytes==0U||bytes>VR_HISTORICAL_SRT_LIMIT) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid canonical SRT receipt proof");return false;
    }
    char task[37],job[37],key[100],gen[16],size[32],digest[65],second[65];
    for(size_t i=0;i<36U;++i) {
        task[i]=(char)tolower((unsigned char)lease->task_id[i]);
        job[i]=(char)tolower((unsigned char)lease->job_id[i]);
    }
    task[36]='\0';job[36]='\0';
    snprintf(key,sizeof(key),"v2/sub/%s/%s/subtitle.srt",task,job);
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    snprintf(size,sizeof(size),"%" PRIu64,bytes);
    const char *p[]={task,lease->workflow_id,job,lease->lease_token,gen,lease->operation_key};
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;bool okay=false;
    /* Original hashes outside the transaction. Verify supplied durable
     * proof first, then reverify after row locks to reject a replaced file. */
    if(!srt_identity(root,key,sha256,bytes,digest,error))return false;
    if(!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!srt_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
       " AND status<>'canceled'::task_status AND stopped_status IS NULL FOR UPDATE",1,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid AND task_id=$1::uuid"
       " AND generation=$3::integer AND current_stage='subtitle' AND state='running' FOR UPDATE",
       3,(const char *const[]){task,p[1],gen},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp() FOR UPDATE",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    /* Original subtitle startup records the exact mirror. Do not register
     * precreated bytes for a job whose stage was never started. */
    if(!srt_row(tx,"SELECT s.id FROM subtitle_jobs s WHERE s.task_id=$1::uuid AND s.id=$2::uuid"
       " AND s.operation_key=$3 AND s.status::text='running' AND s.lease_owner=$4::uuid::text"
       " AND s.lease_until>clock_timestamp() AND s.request_json#>>'{input,type}'='storage'"
       " AND s.request_json#>>'{input,key}'=(SELECT storage_key FROM assets a WHERE a.task_id=$1::uuid"
       " AND a.kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE) FOR UPDATE",
       4,(const char *const[]){task,job,p[5],p[3]},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    /* GC workdir claim is additionally guarded if present. */
    if(!vr_db_transaction_query(tx,"SELECT state='retained' AND task_id=$1::uuid FROM storage_workdirs"
       " WHERE path_key='v2/sub/'||$1::uuid::text FOR UPDATE",1,p,&row,error))goto done;
    if(vr_db_result_rows(row)>0U) {
        const char *retained=vr_db_result_value(row,0,0,NULL);
        if(!retained||strcmp(retained,"t"))goto conflict;
    }
    vr_db_result_free(row);row=NULL;
    if(!srt_command(tx,"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
       " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') ON CONFLICT(storage_key) DO UPDATE"
       " SET retain_until=GREATEST(storage_objects.retain_until,now()+interval '2 days') WHERE"
       " storage_objects.state='live' AND storage_objects.checksum_sha256=EXCLUDED.checksum_sha256"
       " AND storage_objects.size_bytes=EXCLUDED.size_bytes",3,(const char *const[]){key,digest,size},true,error))goto done;
    /* Original mismatches forbid publication; foreign task/kind/version
     * collisions are additionally refused instead of duplicating evidence. */
    if(!srt_row(tx,"SELECT NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1 AND"
       " (task_id<>$4::uuid OR kind::text<>'subtitle_srt' OR (sha256 IS NOT NULL AND sha256<>$2)"
       " OR (size_bytes IS NOT NULL AND size_bytes<>$3::bigint))) AND"
       " NOT EXISTS(SELECT 1 FROM subtitles WHERE storage_key=$1 AND"
       " (task_id<>$4::uuid OR version<>$5::integer OR format::text<>'srt'))",
       5,(const char *const[]){key,digest,size,task,gen},&row,error))goto done;
    const char *matching=vr_db_result_value(row,0,0,NULL);
    if(!matching||strcmp(matching,"t"))goto conflict;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_identity(root,key,digest,bytes,second,error))goto done;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
       " VALUES($1,'workflow',$2::uuid,'subtitle_srt') ON CONFLICT DO NOTHING",2,
       (const char *const[]){key,p[1]},false,error)||
       !srt_command(tx,"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
       " SELECT gen_random_uuid(),$1::uuid,'subtitle_srt'::asset_kind,$2,$3,$4::bigint WHERE NOT EXISTS"
       " (SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text='subtitle_srt')",
       4,(const char *const[]){task,key,digest,size},false,error)||
       !srt_command(tx,"INSERT INTO subtitles(id,task_id,version,format,language,storage_key)"
       " SELECT gen_random_uuid(),$1::uuid,$2::integer,'srt'::subtitle_format,'zh',$3 WHERE NOT EXISTS"
       " (SELECT 1 FROM subtitles WHERE task_id=$1::uuid AND version=$2::integer AND format::text='srt' AND storage_key=$3)",
       3,(const char *const[]){task,gen,key},false,error)||
       !srt_command(tx,"UPDATE tasks SET status='subtitle_ready'::task_status,updated_at=now() WHERE id=$1::uuid"
       " AND status IN ('created','ingested','downloaded','audio_extracted','asr_done','translated')",
       1,p,false,error))goto done;
    /* Do not claim successful registration if a trigger/lock consumed the
     * remainder of the lease. Roll back all rows and never alter bytes. */
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"canonical SRT storage identity mismatch or GC fenced");
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);return okay;
}
