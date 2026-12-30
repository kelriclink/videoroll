#define _POSIX_C_SOURCE 200809L
#include "videoroll/native_subtitle_lease.h"
#include "dubbing_worker.h"
#include "videoroll/storage.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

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
static bool subtitle_claim(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_native_subtitle_lease *lease,bool *claimed,
    vr_db_transaction **snapshot_tx,vr_subtitle_admit admit,void *context,vr_error *error) {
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
    if (snapshot_tx || admit) {
        /* Match the lock order of settlement before taking a job lock. A
         * missing checkpoint or live mirror must leave ordinary ASR alone. */
        static const char *const checks[]={
            "SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND stopped_status IS NULL"
            " AND status NOT IN ('canceled','published','publishing') FOR UPDATE SKIP LOCKED",
            "SELECT id FROM vr2_workflows w WHERE task_id=$1::uuid AND id=$2::uuid AND state='running'"
            " AND current_stage='subtitle' AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer"
            " WHERE newer.task_id=w.task_id AND newer.generation>w.generation) FOR UPDATE SKIP LOCKED"};
        for (size_t i=0;i<2U;++i) {
            if (!vr_db_transaction_query(tx,checks[i],(int)i+1,(const char *const[]){task,workflow},&r,error)) goto done;
            bool present=vr_db_result_rows(r)==1U;
            vr_db_result_free(r);r=NULL;
            if (!present) goto commit;
        }
    }
    if(admit){
        bool eligible=false;
        if(!admit(tx,context,&eligible,error))goto done;
        if(!eligible)goto commit;
    }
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
    if (snapshot_tx && *claimed) {
        if (!vr_db_transaction_query(tx,
            "UPDATE subtitle_jobs s SET status='running',lease_owner=j.lease_token::text,"
            " lease_until=j.lease_until,heartbeat_at=now(),error_message=NULL,updated_at=now()"
            " FROM vr2_jobs j WHERE s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key"
            " AND j.id=$1::uuid AND j.lease_token=$2::uuid AND j.state='running' AND j.lease_until>clock_timestamp()"
            " AND s.status::text IN ('queued','running') AND (s.lease_until IS NULL OR s.lease_until<=clock_timestamp())"
            " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=j.task_id AND a.kind='segments_json'"
            " AND a.storage_key='v2/sub/'||j.task_id::text||'/'||j.id::text||'/segments.json')"
            " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=j.task_id AND a.kind='subtitle_srt'"
            " AND a.storage_key='v2/sub/'||j.task_id::text||'/'||j.id::text||'/subtitle.srt') RETURNING s.id",
            2,(const char *const[]){lease->job_id,lease->lease_token},&r,error)) goto done;
        if (vr_db_result_rows(r)!=1U) {
            *claimed=false;
            okay=true;
            goto done; /* Roll back both the claim and its event. */
        }
        vr_db_result_free(r);
        *snapshot_tx=tx;
        return true;
    }
commit:
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid claimed subtitle lease");
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if (!okay) {memset(lease,0,sizeof(*lease));*claimed=false;}
    return okay;
}
bool vr_native_subtitle_claim(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_native_subtitle_lease *lease,bool *claimed,vr_error *error) {
    return subtitle_claim(db,task,workflow,seconds,lease,claimed,NULL,NULL,NULL,error);
}
bool vr_native_subtitle_claim_external(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_subtitle_admit admit,void *context,vr_native_subtitle_lease *lease,
    bool *claimed,vr_error *error) {
    if(!admit){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing subtitle admission policy");return false;}
    return subtitle_claim(db,task,workflow,seconds,lease,claimed,NULL,admit,context,error);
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
/* Only the external, translated subtitle path can create a new parallel job.
 * Snapshot/legacy completion keeps the original ordinary-only gate. */
bool vr_subtitle_external_policy(vr_db_transaction *tx,const char *workflow,
    const vr_config *config,bool *parallel,vr_error *error) {
    bool local=config&&!config->remote_renderer_enabled&&vr_dubbing_runtime_ready(config);
    vr_db_result *row=NULL;
    bool okay=srt_row(tx,"WITH selected AS (SELECT configuration c,COALESCE((SELECT value_json FROM app_settings"
       " WHERE key='subtitle.auto_profile'),'{}'::jsonb) profile FROM vr2_workflows"
       " WHERE id=$1::uuid AND state='running' AND current_stage='subtitle'),"
       " opts AS (SELECT c,profile,COALESCE(c->'auto_publish_platforms',profile->'auto_publish_platforms','[]'::jsonb) platforms,"
       " COALESCE(CASE WHEN jsonb_typeof(c#>'{dubbing,enabled}')='boolean' THEN (c#>>'{dubbing,enabled}')::boolean END,"
       " CASE WHEN jsonb_typeof(c->'auto_dub_p2')='boolean' THEN (c->>'auto_dub_p2')::boolean END,"
       " profile->'auto_dub_p2'='true'::jsonb,false) dub FROM selected)"
       " SELECT dub FROM opts WHERE jsonb_typeof(c)='object'"
       " AND NOT(c ?| ARRAY['selective_retranslate','subtitle_resume_plan','after_render_publish','bilibili_direct_v1',"
       " 'auto_publish_dubbing_job_id','post_publish_p2','source_recovery'])"
       " AND NOT COALESCE(c->'parallel_echo'='true'::jsonb,false) AND NOT COALESCE(c->'parallel_youdub'='true'::jsonb,false)"
       " AND NOT COALESCE(c->'manual_download_only'='true'::jsonb,false)"
       " AND (NOT dub OR ($2::boolean AND COALESCE(c#>'{subtitle,translate_enabled}',profile->'translate_enabled','true')='true'::jsonb"
       " AND COALESCE(c#>>'{subtitle,target_lang}',profile->>'target_lang','zh')='zh'"
       " AND COALESCE(c->'auto_publish',profile->'auto_publish','false'::jsonb)='false'::jsonb"
       " AND COALESCE(c#>>'{dubbing,provider}',c#>>'{dubbing,tts_provider}','voxcpm2')='voxcpm2'))"
       " AND CASE WHEN jsonb_typeof(platforms)='array' THEN jsonb_array_length(platforms)<=4"
       " AND NOT EXISTS(SELECT 1 FROM jsonb_array_elements(platforms) v WHERE v NOT IN"
       " ('\"bilibili\"'::jsonb,'\"douyin\"'::jsonb,'\"xiaohongshu\"'::jsonb,'\"kuaishou\"'::jsonb)) ELSE false END",
        2,(const char *const[]){workflow,local?"true":"false"},&row,error);
    if(okay&&parallel)*parallel=!strcmp(vr_db_result_value(row,0,0,NULL),"t");
    vr_db_result_free(row);return okay;
}

bool vr_native_subtitle_render_policy(vr_db_transaction *tx,const char *workflow,vr_error *error) {
    return vr_subtitle_external_policy(tx,workflow,NULL,NULL,error);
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
    if(!vr_native_subtitle_render_policy(tx,p[1],error))goto done;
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

/* Current native checkpoint recovery is distinct from the historical reuse
 * result, and from fresh ASR. Only already registered artifacts are read. */
#define VR_SNAPSHOT_RECEIPT_LIMIT (1024U*1024U)
static bool snapshot_live(vr_db_transaction *tx,const char *const p[],vr_error *error) {
    vr_db_result *r=NULL;
    bool okay=srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' AND lease_until>clock_timestamp()",6,p,&r,error);
    vr_db_result_free(r);return okay;
}
/* Verify the freshly installed attempt-owned inode, not just matching bytes. */
static bool fresh_log_identity(const char *root,const char *key,int owned,
    const char *header,size_t n,vr_error *error) {
    struct stat a,b,c;uint64_t size=0;int fd=-1,again=-1;bool okay=false;char data[256];
    if(n==0U||n>=sizeof(data)||fstat(owned,&a)!=0||!S_ISREG(a.st_mode)||
       a.st_nlink!=1||a.st_size<0||(uint64_t)a.st_size!=n)goto mismatch;
    fd=vr_storage_open_file(root,key,&size,error);
    if(fd<0)goto done;
    if(size!=n||fstat(fd,&b)!=0||b.st_nlink!=1||!srt_same_inode(&a,&b))goto mismatch;
    ssize_t count;
    do {count=pread(owned,data,n,0);}while(count<0&&errno==EINTR);
    if(count<0||(size_t)count!=n||memcmp(data,header,n))goto mismatch;
    again=vr_storage_open_file(root,key,&size,error);
    if(again<0)goto done;
    if(size!=n||fstat(again,&c)!=0||c.st_nlink!=1||!srt_same_inode(&a,&c)||
       fstat(owned,&b)!=0||b.st_nlink!=1||!srt_same_inode(&a,&b))goto mismatch;
    okay=true;goto done;
mismatch:
    vr_error_set(error,VR_ERROR_CONFLICT,"fresh fixture log inode or header changed");
done:
    if(fd>=0)(void)close(fd);
    if(again>=0)(void)close(again);
    return okay;
}
static bool fresh_log_unregistered(vr_db_transaction *tx,const char *key,vr_error *error) {
    vr_db_result *r=NULL;
    bool okay=srt_row(tx,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1)"
        " AND NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1)",1,
        (const char *const[]){key},&r,error);
    vr_db_result_free(r);return okay;
}

/* Opaque same-process ownership: only the fresh creation path can mint it.
 * Never reconstruct a context from an existing mutable log name or digest. */
struct vr_native_subtitle_fixture_owned_log {
    vr_db_pool *db;
    char *root;
    vr_native_subtitle_lease lease;
    vr_storage_new_file *installed;
    int fd;
    bool append_attempted;
};

/* Original asr::start_original_subtitle_job INSERT/conflict branches.
 * Deliberately synthetic ordinary configuration and existing immutable log.
 * New-row request is the exact original defaults for one synthetic model,
 * not general profile/provider resolution. No production dispatcher. */
static bool fixture_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,bool create,bool fresh,
    vr_native_subtitle_fixture_owned_log *retained,vr_error *error) {
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;bool okay=false,header_commit_attempted=false;
    vr_storage_new_stream *stream=NULL;vr_storage_new_file *installed=NULL;int owned_fd=-1;
    char task[37],job[37],gen[16],log[100],raw[80],sha[65],verified[65],size[32],header[128];
    int64_t bytes=0;size_t header_n=0;
    if(!db||!root||!lease||!error||lease->generation<1||
       !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
       !memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
       !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
       !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
       !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))||
       !uuid_text(lease->task_id)||!uuid_text(lease->workflow_id)||
       !uuid_text(lease->job_id)||!uuid_text(lease->lease_token)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid fixture subtitle startup lease");return false;
    }
    /* A second explicit synthetic boundary for constructing, rather than
     * refreshing, the request. Never inspect or read credentials. */
    if(create) {
        const char *endpoint=getenv("VIDEOROLL_V2_ASR_ENDPOINT"),*model=getenv("VIDEOROLL_V2_ASR_MODEL");
        if(!endpoint||strcmp(endpoint,"http://127.0.0.1:1/audio/transcriptions")||
           !model||strcmp(model,"synthetic-subtitle-start-v1")) {
            vr_error_set(error,VR_ERROR_CONFLICT,"synthetic startup endpoint/model marker required");return false;
        }
    }
    for(size_t i=0;i<36U;++i){task[i]=(char)tolower((unsigned char)lease->task_id[i]);job[i]=(char)tolower((unsigned char)lease->job_id[i]);}
    task[36]='\0';job[36]='\0';
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    snprintf(log,sizeof(log),"log/%s/subtitle_%s.log",task,job);
    snprintf(raw,sizeof(raw),"raw/%s/unread-source.mp4",task);
    const char *p[]={task,lease->workflow_id,job,lease->lease_token,gen,lease->operation_key};
    if(fresh) {
        /* Additional service-side defense: only a private owned fixture root. */
        struct stat st;
        static const char prefix[]="/tmp/vr-native-subtitle-tick-new-";
        const char *name=strncmp(root,prefix,sizeof(prefix)-1U)?NULL:root+sizeof(prefix)-1U;
        if(!create||!name||!*name||strlen(name)>20U||
           strspn(name,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_")!=strlen(name)||
           lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&07777)!=0700)goto conflict;
        int n=snprintf(header,sizeof(header),"asr: native subtitle job %s started\n",job);
        if(n<0||(size_t)n>=sizeof(header))goto conflict;
        header_n=(size_t)n;
    }
begin:
    if(!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!srt_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND source_type='local'"
       " AND stopped_status IS NULL AND status NOT IN ('canceled','publishing','published') FOR UPDATE",1,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid AND task_id=$1::uuid AND generation=$3::integer"
       " AND state='running' AND current_stage='subtitle' AND configuration=("
       " '{\"auto_publish\":false,\"auto_dub_p2\":false,\"auto_publish_platforms\":[],"
       "\"subtitle\":{\"youtube_subtitle_mode\":\"off\"}}'::jsonb||"
       " jsonb_build_object('native_subtitle_fixture_v1',$4::text)) FOR UPDATE",
       4,(const char *const[]){task,p[1],gen,retained?"startup_fresh_log_append":fresh?"startup_fresh_log":create?"startup_new":"startup"},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' FOR UPDATE",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!snapshot_live(tx,p,error))goto done;
    /* Lock settings identities, not raw provider configuration. Only the
     * exact boolean comparisons below inspect values on the DB side. */
    if(!vr_db_transaction_query(tx,"SELECT key FROM app_settings WHERE key IN"
       " ('subtitle.auto_profile','subtitle.asr','subtitle.translate') ORDER BY key FOR SHARE",0,NULL,&row,error))goto done;
    if(vr_db_result_rows(row)!=3U)goto conflict;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT 1 WHERE EXISTS(SELECT 1 FROM app_settings WHERE key='subtitle.auto_profile'"
       " AND value_json='{\"auto_dub_p2\":false,\"auto_publish\":false,\"auto_publish_platforms\":[]}'::jsonb)"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='subtitle.asr' AND value_json='{}'::jsonb)"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='subtitle.translate' AND value_json='{}'::jsonb)",
       0,NULL,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(create) {
        /* Only the known synthetic latest raw key, never the media bytes.
         * Never convert an existing/conflicting mirror into a new admission. */
        if(!srt_row(tx,"SELECT (SELECT storage_key FROM assets a WHERE a.task_id=$1::uuid"
           " AND a.kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE)=$2"
           " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.id=$3::uuid)",
           3,(const char *const[]){task,raw,job},&row,error))goto done;
        const char *valid=vr_db_result_value(row,0,0,NULL);
        if(!valid||strcmp(valid,"t"))goto conflict;
    } else if(!srt_row(tx,"SELECT s.id FROM subtitle_jobs s WHERE s.task_id=$1::uuid AND s.id=$2::uuid"
       " AND s.operation_key=$3 AND s.logs_key=$4 AND s.request_json#>>'{input,type}'='storage'"
       " AND s.request_json#>>'{input,key}'=(SELECT storage_key FROM assets a WHERE a.task_id=$1::uuid"
       " AND a.kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE) FOR UPDATE",
       4,(const char *const[]){task,job,p[5],log},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(fresh) {
        /* Rust atomic_write commits separately before the mirror INSERT.
         * Existing no-replace stream is more conservative than rename.
         * The pinned archive fd is carried into the second transaction. */
        if(!fresh_log_unregistered(tx,log,error)||!snapshot_live(tx,p,error))goto done;
        if(owned_fd<0) {
            if(!vr_storage_new_stream_begin(root,log,&stream,error)||
               !vr_storage_new_stream_write(stream,header,header_n,error)||
               !snapshot_live(tx,p,error)||
               !vr_storage_new_stream_publish(&stream,&installed,&owned_fd,error)||
               !fresh_log_identity(root,log,owned_fd,header,header_n,error)||
               !fresh_log_unregistered(tx,log,error)||!snapshot_live(tx,p,error))goto done;
            /* Preserve the installed header on all attempted COMMIT outcomes.
             * A later mirror failure must not erase a committed header. */
            header_commit_attempted=true;
            bool committed=vr_db_transaction_commit(tx,error);tx=NULL;
            if(!committed)goto done;
            goto begin;
        }
        if(!fresh_log_identity(root,log,owned_fd,header,header_n,error)||
           !snapshot_live(tx,p,error))goto done;
    } else {
    if(!srt_row(tx,"SELECT sha256,size_bytes::text FROM assets a WHERE task_id=$1::uuid AND kind='log' AND storage_key=$2"
       " AND sha256 IS NOT NULL AND size_bytes>0 AND NOT EXISTS(SELECT 1 FROM assets x WHERE x.storage_key=$2"
       " AND (x.id<>a.id)) FOR UPDATE",
       2,(const char *const[]){task,log},&row,error))goto done;
    const char *digest=vr_db_result_value(row,0,0,NULL);
    if(!digest||strlen(digest)!=64U||strspn(digest,"0123456789abcdef")!=64U||
       !parse_integer(vr_db_result_value(row,0,1,NULL),&bytes)||bytes<=0||bytes>VR_HISTORICAL_SRT_LIMIT)goto conflict;
    memcpy(sha,digest,65U);
    snprintf(size,sizeof(size),"%" PRId64,bytes);
    vr_db_result_free(row);row=NULL;
    /* Historical log may predate the registry; any existing object must
     * remain live and match exact immutable metadata, never resurrect GC. */
    if(!vr_db_transaction_query(tx,"SELECT state='live' AND checksum_sha256=$2 AND size_bytes=$3::bigint"
       " FROM storage_objects WHERE storage_key=$1 FOR UPDATE",3,(const char *const[]){log,sha,size},&row,error))goto done;
    if(vr_db_result_rows(row)>0U) {
        const char *valid=vr_db_result_value(row,0,0,NULL);
        if(!valid||strcmp(valid,"t"))goto conflict;
    }
    vr_db_result_free(row);row=NULL;
    if(!snapshot_live(tx,p,error)||!srt_identity(root,log,sha,(uint64_t)bytes,verified,error)||
       !snapshot_live(tx,p,error))goto done;
    }
    if(create) {
        /* Exact Rust default SubtitleProfile/RenderProfile under the fixed
         * fixture configuration. JSONB is built from typed parameters and
         * immutable constants; no environment provider/model resolution. */
        if(!srt_command(tx,"INSERT INTO subtitle_jobs(id,task_id,status,progress,request_json,logs_key,operation_key,created_at,lease_owner,lease_until,heartbeat_at)"
           " SELECT j.id,j.task_id,'running',0,jsonb_build_object('task_id',j.task_id,'runtime_profile',false,'resume',false,"
           " 'input',jsonb_build_object('type','storage','key',$8::text),'prefer_youtube_subtitles',false,'youtube_subtitle_mode','off',"
           " 'asr','{\"engine\":\"auto\",\"language\":\"auto\",\"model\":\"synthetic-subtitle-start-v1\"}'::jsonb,"
           " 'translate','{\"enabled\":true,\"target_lang\":\"zh\",\"provider\":\"openai\",\"style\":\"口语自然\","
           "\"batch_size\":null,\"parallelism\":null,\"enable_summary\":null,\"bilingual\":false}'::jsonb,"
           " 'output','{\"formats\":[\"srt\",\"ass\"],\"render\":{\"burn_in\":true,\"soft_sub\":false,\"video_codec\":\"h264\","
           "\"use_intel_gpu\":false,\"video_crf\":null,\"video_preset\":null,\"rate_control\":null,\"bitrate_kbps\":null,"
           "\"ass_style\":\"clean_white\",\"primary_font_scale_percent\":100,\"secondary_font_scale_percent\":100}}'::jsonb,"
           " 'artifacts','{}'::jsonb,'output_prefix','sub/'||j.task_id::text||'/'),$7,j.operation_key,j.created_at,j.lease_token::text,j.lease_until,now()"
           " FROM vr2_jobs j WHERE j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.id=$3::uuid AND j.lease_token=$4::uuid"
           " AND j.generation=$5::integer AND j.operation_key=$6 AND j.stage='subtitle' AND j.state='running'"
           " AND j.lease_until>clock_timestamp() ON CONFLICT DO NOTHING",8,
           (const char *const[]){p[0],p[1],p[2],p[3],p[4],p[5],log,raw},true,error))goto done;
    /* Existing-row UPDATE only: same original ON CONFLICT columns. */
    } else if(!srt_command(tx,"UPDATE subtitle_jobs s SET status='running',error_message=NULL,"
       " lease_owner=j.lease_token::text,lease_until=j.lease_until,heartbeat_at=now(),updated_at=now()"
       " FROM vr2_jobs j WHERE s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key"
       " AND j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.id=$3::uuid AND j.lease_token=$4::uuid"
       " AND j.generation=$5::integer AND j.operation_key=$6 AND j.stage='subtitle' AND j.state='running'"
       " AND j.lease_until>clock_timestamp()",6,p,true,error))goto done;
    if(!snapshot_live(tx,p,error))goto done;
    if(fresh) {
        if(!fresh_log_unregistered(tx,log,error)||
           !fresh_log_identity(root,log,owned_fd,header,header_n,error))goto done;
    } else if(!srt_identity(root,log,sha,(uint64_t)bytes,verified,error))goto done;
    if(!snapshot_live(tx,p,error))goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"fixture subtitle startup evidence mismatched or unsupported");
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    if(okay&&retained) {
        if(!fresh||!header_commit_attempted||!installed||owned_fd<0) {
            vr_error_set(error,VR_ERROR_CONFLICT,"owned fixture log handoff unavailable");okay=false;
        } else {
            retained->fd=owned_fd;retained->installed=installed;owned_fd=-1;installed=NULL;
        }
    }
    if(owned_fd>=0)(void)close(owned_fd);
    if(stream)(void)vr_storage_new_stream_abort(&stream,NULL);
    if(installed) {
        vr_error cleanup;
        if(!vr_storage_new_file_finish(installed,header_commit_attempted,&cleanup)&&okay) {
            *error=cleanup;okay=false;
        }
    }
    return okay;
}
bool vr_native_subtitle_refresh_fixture_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_error *error) {
    return fixture_start(db,root,lease,false,false,NULL,error);
}
bool vr_native_subtitle_insert_fixture_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_error *error) {
    return fixture_start(db,root,lease,true,false,NULL,error);
}
bool vr_native_subtitle_insert_fixture_fresh_log_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_error *error) {
    return fixture_start(db,root,lease,true,true,NULL,error);
}
void vr_native_subtitle_fixture_owned_log_finish(vr_native_subtitle_fixture_owned_log *owned) {
    if(!owned)return;
    if(owned->fd>=0)(void)close(owned->fd);
    if(owned->installed)(void)vr_storage_new_file_finish(owned->installed,true,NULL);
    free(owned->root);free(owned);
}

bool vr_native_subtitle_fixture_owned_log_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_native_subtitle_fixture_owned_log **out,vr_error *error) {
    if(out)*out=NULL;
    if(!db||!root||!lease||!out||!error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid owned fixture log startup");return false;
    }
    vr_native_subtitle_fixture_owned_log *owned=calloc(1U,sizeof(*owned));
    if(!owned){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"owned fixture log allocation failed");return false;}
    owned->fd=-1;owned->db=db;owned->root=strdup(root);owned->lease=*lease;
    if(!owned->root) {
        vr_native_subtitle_fixture_owned_log_finish(owned);
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"owned fixture log root allocation failed");return false;
    }
    if(!fixture_start(db,root,lease,true,true,owned,error)){
        vr_native_subtitle_fixture_owned_log_finish(owned);return false;
    }
    *out=owned;return true;
}

static bool fixture_finished_line(char line[128],size_t *length,vr_error *error) {
    struct timespec ts;struct tm utc;char base[32],fraction[16]="";
    if(clock_gettime(CLOCK_REALTIME,&ts)!=0||!gmtime_r(&ts.tv_sec,&utc)||
       !strftime(base,sizeof(base),"%Y-%m-%dT%H:%M:%S",&utc))goto invalid;
    if(ts.tv_nsec!=0L) {
        int n;
        if(ts.tv_nsec%1000000L==0L)n=snprintf(fraction,sizeof(fraction),".%03ld",ts.tv_nsec/1000000L);
        else if(ts.tv_nsec%1000L==0L)n=snprintf(fraction,sizeof(fraction),".%06ld",ts.tv_nsec/1000L);
        else n=snprintf(fraction,sizeof(fraction),".%09ld",ts.tv_nsec);
        if(n<0||(size_t)n>=sizeof(fraction))goto invalid;
    }
    int n=snprintf(line,128,"%s%s+00:00 subtitle processing finished; cues=0\n",base,fraction);
    if(n<0||n>=128)goto invalid;
    *length=(size_t)n;return true;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"synthetic log UTC timestamp unavailable");return false;
}

typedef struct {
    vr_db_transaction *tx;
    const char *const *params;
} fixture_append_guard;
static bool fixture_append_live(void *context,vr_error *error) {
    fixture_append_guard *guard=context;
    return snapshot_live(guard->tx,guard->params,error);
}

/* Original asr::original_log first-success append and the corresponding
 * mutable legacy asset ledger only. No stage outcome, provider or media.
 * Every error after an attempted append preserves the already committed
 * header and any appended bytes; an uncertain COMMIT is never retried. */
bool vr_native_subtitle_fixture_owned_log_append(vr_db_pool *db,
    vr_native_subtitle_fixture_owned_log *owned,vr_error *error) {
    if(!db||!owned||!error||db!=owned->db||!owned->installed||owned->fd<0||owned->append_attempted) {
        vr_error_set(error,VR_ERROR_CONFLICT,"owned fixture log not appendable");return false;
    }
    owned->append_attempted=true;
    const vr_native_subtitle_lease *lease=&owned->lease;
    char task[37],job[37],gen[16],log[100],raw[80],header[128],line[128],whole[256];
    for(size_t i=0;i<36U;++i){task[i]=(char)tolower((unsigned char)lease->task_id[i]);job[i]=(char)tolower((unsigned char)lease->job_id[i]);}
    task[36]='\0';job[36]='\0';
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    snprintf(log,sizeof(log),"log/%s/subtitle_%s.log",task,job);
    snprintf(raw,sizeof(raw),"raw/%s/unread-source.mp4",task);
    int head=snprintf(header,sizeof(header),"asr: native subtitle job %s started\n",job);
    if(head<0||(size_t)head>=sizeof(header)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"synthetic header unavailable");return false;
    }
    const size_t header_n=(size_t)head;size_t line_n=0;
    const char *p[]={task,lease->workflow_id,job,lease->lease_token,gen,lease->operation_key};
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;bool okay=false;
    if(!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!srt_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND source_type='local'"
       " AND stopped_status IS NULL AND status NOT IN ('canceled','publishing','published') FOR UPDATE",1,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid AND task_id=$1::uuid AND generation=$3::integer"
       " AND state='running' AND current_stage='subtitle' AND configuration="
       " '{\"auto_publish\":false,\"auto_dub_p2\":false,\"auto_publish_platforms\":[],"
       "\"subtitle\":{\"youtube_subtitle_mode\":\"off\"},\"native_subtitle_fixture_v1\":\"startup_fresh_log_append\"}'::jsonb FOR UPDATE",
       3,(const char *const[]){task,p[1],gen},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
       " AND id=$3::uuid AND lease_token=$4::uuid AND generation=$5::integer AND operation_key=$6"
       " AND stage='subtitle' AND state='running' FOR UPDATE",6,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!snapshot_live(tx,p,error))goto done;
    if(!srt_row(tx,"SELECT s.id FROM subtitle_jobs s WHERE s.task_id=$1::uuid AND s.id=$2::uuid"
       " AND s.operation_key=$3 AND s.status::text='running' AND s.lease_owner=$4::uuid::text"
       " AND s.lease_until>clock_timestamp() AND s.logs_key=$5 AND s.request_json#>>'{input,type}'='storage'"
       " AND s.request_json#>>'{input,key}'=$6"
       " AND $6=(SELECT storage_key FROM assets a WHERE a.task_id=$1::uuid AND kind='video_raw'"
       " ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE) FOR UPDATE",
       6,(const char *const[]){task,job,p[5],p[3],log,raw},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!fresh_log_unregistered(tx,log,error)||!snapshot_live(tx,p,error)||
       !fresh_log_identity(owned->root,log,owned->fd,header,header_n,error)||
       !snapshot_live(tx,p,error)||!fixture_finished_line(line,&line_n,error))goto done;
    memcpy(whole,header,header_n);memcpy(whole+header_n,line,line_n);
    fixture_append_guard guard={tx,p};
    if(!vr_storage_new_file_append_owned(owned->installed,owned->fd,header,header_n,line,line_n,
       fixture_append_live,&guard,error)||
       !fresh_log_identity(owned->root,log,owned->fd,whole,header_n+line_n,error)||
       !snapshot_live(tx,p,error)||!fresh_log_unregistered(tx,log,error))goto done;
    if(!srt_command(tx,"INSERT INTO assets(id,task_id,kind,storage_key)"
       " SELECT gen_random_uuid(),$1::uuid,'log'::asset_kind,$2"
       " WHERE NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='log'::asset_kind AND storage_key=$2)",
       2,(const char *const[]){task,log},true,error))goto done;
    if(!srt_row(tx,"SELECT 1 WHERE (SELECT count(*) FROM assets WHERE storage_key=$2)=1"
       " AND EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='log' AND storage_key=$2"
       " AND sha256 IS NULL AND size_bytes IS NULL AND duration_ms IS NULL)"
       " AND NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$2)",
       2,(const char *const[]){task,log},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!fresh_log_identity(owned->root,log,owned->fd,whole,header_n+line_n,error)||
       !snapshot_live(tx,p,error))goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    return okay;
}

static bool snapshot_depth(const char *raw,size_t n) {
    unsigned d=0;bool quoted=false,escaped=false;
    for(size_t i=0;i<n;++i) {
        char ch=raw[i];
        if(quoted) {
            if(escaped)escaped=false;else if(ch=='\\')escaped=true;else if(ch=='"')quoted=false;
        } else if(ch=='"')quoted=true;
        else if(ch=='{'||ch=='['){if(++d>127U)return false;}
        else if(ch=='}'||ch==']'){if(!d)return false;--d;}
    }
    return true;
}
static bool snapshot_buffer_hash(const char *data,size_t n,const char *expected) {
    static const char digits[]="0123456789abcdef";
    unsigned char raw[32];char actual[65];
    if(!vr_crypto_sha256((const unsigned char*)data,n,raw))return false;
    for(size_t i=0;i<32U;++i){actual[i*2U]=digits[raw[i]>>4U];actual[i*2U+1U]=digits[raw[i]&15U];}
    actual[64]='\0';vr_crypto_clear(raw,sizeof(raw));
    return strcmp(actual,expected)==0;
}
typedef struct {char sha[65];uint64_t bytes;char *data;size_t length;} snapshot_proof;
static bool snapshot_registered(vr_db_transaction *tx,const char *root,const char *const p[],
    const char *key,const char *kind,const char *format,bool read,snapshot_proof *proof,vr_error *error) {
    vr_db_result *r=NULL;bool okay=false;
    if(!srt_row(tx,"SELECT a.sha256,a.size_bytes::text FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key"
       " JOIN storage_object_refs ref ON ref.storage_key=o.storage_key AND ref.owner_type='workflow' AND ref.owner_id=$4::uuid AND ref.role=$3"
       " WHERE a.task_id=$1::uuid AND a.storage_key=$2 AND a.kind::text=$3"
       " AND a.sha256 IS NOT NULL AND a.size_bytes>0 AND o.state='live' AND o.checksum_sha256=a.sha256 AND o.size_bytes=a.size_bytes"
       " AND NOT EXISTS(SELECT 1 FROM assets x WHERE x.storage_key=$2 AND (x.task_id<>$1::uuid OR x.kind::text<>$3"
       " OR (x.sha256 IS NOT NULL AND x.sha256<>a.sha256) OR (x.size_bytes IS NOT NULL AND x.size_bytes<>a.size_bytes)))"
       " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a,o,ref",
       4,(const char *const[]){p[0],key,kind,p[1]},&r,error))goto done;
    const char *sha=vr_db_result_value(r,0,0,NULL);int64_t bytes=0;
    if(!sha||strlen(sha)!=64U||strspn(sha,"0123456789abcdef")!=64U||
       !parse_integer(vr_db_result_value(r,0,1,NULL),&bytes)||bytes<=0||bytes>VR_HISTORICAL_SRT_LIMIT)goto conflict;
    memcpy(proof->sha,sha,65U);proof->bytes=(uint64_t)bytes;
    vr_db_result_free(r);r=NULL;
    if(format) {
        if(!srt_row(tx,"SELECT id FROM subtitles WHERE task_id=$1::uuid AND storage_key=$2"
           " AND version=$3::integer AND format::text=$4 AND language='zh'"
           " AND NOT EXISTS(SELECT 1 FROM subtitles x WHERE x.storage_key=$2 AND"
           " (x.task_id<>$1::uuid OR x.version<>$3::integer OR x.format::text<>$4)) FOR UPDATE",
           4,(const char *const[]){p[0],key,p[4],format},&r,error))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!snapshot_live(tx,p,error))goto done;
    char verified[65];
    if(!srt_identity(root,key,proof->sha,proof->bytes,verified,error))goto done;
    if(read) {
        if(!vr_storage_read_file(root,key,VR_HISTORICAL_SRT_LIMIT,&proof->data,&proof->length,error))goto done;
        if(proof->length!=proof->bytes||!snapshot_buffer_hash(proof->data,proof->length,proof->sha))goto conflict;
    }
    okay=true;goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"current subtitle snapshot proof differs or incomplete");
done:
    vr_db_result_free(r);return okay;
}
static vr_json_value snapshot_field(const vr_json_document *d,vr_json_value obj,const char *key) {
    return vr_json_object_get_last_value(d,obj,key);
}
static bool snapshot_u64(const vr_json_document *d,vr_json_value obj,const char *key,uint64_t *n) {
    return vr_json_value_u64(d,snapshot_field(d,obj,key),n);
}
typedef struct {const char *srt;size_t length,offset;} snapshot_srt_match;
static bool match_part(snapshot_srt_match *m,const char *part,size_t n) {
    if(!m)return true;
    if(n>m->length-m->offset||memcmp(m->srt+m->offset,part,n))return false;
    m->offset+=n;return true;
}
/* Exact Rust str::trim whitespace, byte-length limit and UTF8 boundaries. */
static bool trimmed_text(const char **value,size_t *n) {
    if(!*value||*n>20000U||memchr(*value,'\0',*n))return false;
    int32_t cursor=0,end=(int32_t)*n,start=-1,last=0;
    while(cursor<end) {
        int32_t at=cursor;UChar32 ch;U8_NEXT((const uint8_t*)*value,cursor,end,ch);
        if(ch<0)return false;
        if(!u_isUWhiteSpace(ch)){if(start<0)start=at;last=cursor;}
    }
    if(start<0){*n=0;return true;}
    *value+=start;*n=(size_t)(last-start);return true;
}
static void srt_stamp(uint64_t ms,char out[48]) {
    uint64_t sec=ms/1000U;
    snprintf(out,48U,"%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ",%03" PRIu64,
             sec/3600U,(sec/60U)%60U,sec%60U,ms%1000U);
}
static bool snapshot_cue(const vr_json_document *doc,vr_json_value cue,size_t index,void *context) {
    uint64_t start=0,end=0;const char *text=NULL,*second=NULL;size_t len=0,sec_n=0;
    if(!vr_json_value_is_object(doc,cue)||!snapshot_u64(doc,cue,"start_ms",&start)||
       !snapshot_u64(doc,cue,"end_ms",&end)||start>=end||
       !vr_json_value_is_string(doc,snapshot_field(doc,cue,"text"),&text,&len)||!trimmed_text(&text,&len))return false;
    vr_json_value optional=snapshot_field(doc,cue,"secondary_text");
    if(optional&&!vr_json_value_is_null(doc,optional)&&
       (!vr_json_value_is_string(doc,optional,&second,&sec_n)||!trimmed_text(&second,&sec_n)))return false;
    optional=snapshot_field(doc,cue,"confidence");double confidence;
    if(optional&&!vr_json_value_is_null(doc,optional)&&
       (!vr_json_value_number(doc,optional,&confidence)||!isfinite(confidence)))return false;
    snapshot_srt_match *m=context;
    if(!m)return true;
    char a[48],b[48],head[128];srt_stamp(start,a);srt_stamp(end,b);
    int n=snprintf(head,sizeof(head),"%zu\n%s --> %s\n",index+1U,a,b);
    return n>0&&(size_t)n<sizeof(head)&&match_part(m,head,(size_t)n)&&match_part(m,text,len)&&
        (!sec_n||(match_part(m,"\n",1U)&&match_part(m,second,sec_n)))&&match_part(m,"\n\n",2U);
}
static bool snapshot_array(const vr_json_document *d,vr_json_value obj,const char *key,size_t *count,void *ctx) {
    vr_json_value a=snapshot_field(d,obj,key);
    if(!vr_json_value_is_array(d,a))return false;
    *count=vr_json_value_size(d,a);
    return *count>0U&&*count<=250000U&&vr_json_array_visit(d,a,snapshot_cue,ctx);
}
/* Return the exact original current-job recovered receipt, but require
 * explicit valid timing/quality metadata and exact SRT bytes. ASS styling
 * is not regenerated; already registered ASS bytes are independently verified. */
static bool snapshot_receipt(const snapshot_proof *seg,const snapshot_proof *srt,
    const char *raw_sha,const char *srt_key,const char *seg_key,const char *ass_key,
    bool *export_ass,char **receipt,vr_error *error) {
    vr_json_document *src=NULL,*out=NULL;bool okay=false,flag=false;
    *receipt=NULL;
    if(!snapshot_depth(seg->data,seg->length)||
       !vr_json_parse(seg->data,seg->length,VR_HISTORICAL_SRT_LIMIT,&src,error)||
       !vr_json_root_is_object(src))goto invalid;
    vr_json_value obj=vr_json_root_value(src),quality=snapshot_field(src,obj,"subtitle_quality");
    vr_json_value readability=snapshot_field(src,obj,"readability");
    vr_json_value no_speech=snapshot_field(src,obj,"no_speech");
    const char *source_sha=NULL;size_t sha_len=0,source=0,translated=0,display=0;
    uint64_t version=0,score=0,count=0,source_count=0,translated_count=0,read_count=0;
    snapshot_srt_match m={srt->data,srt->length,0U};
    if(!vr_json_value_is_bool(src,snapshot_field(src,obj,"export_ass"),export_ass)||
       !vr_json_value_is_bool(src,snapshot_field(src,obj,"translation"),&flag)||
       !vr_json_value_is_bool(src,snapshot_field(src,obj,"render_bilingual"),&flag)||
       (no_speech&&(!vr_json_value_is_bool(src,no_speech,&flag)||flag))||
       !vr_json_value_is_string(src,snapshot_field(src,obj,"source_video_sha256"),&source_sha,&sha_len)||
       sha_len!=64U||strncasecmp(raw_sha,source_sha,64U)||
       !snapshot_array(src,obj,"source",&source,NULL)||!snapshot_array(src,obj,"translated",&translated,NULL)||
       !snapshot_array(src,obj,"render_display",&display,&m)||m.offset!=m.length||
       !vr_json_value_is_object(src,quality)||!vr_json_value_is_object(src,readability)||
       !snapshot_u64(src,quality,"version",&version)||version!=1U||
       !snapshot_u64(src,quality,"score",&score)||score>100U||
       !snapshot_u64(src,quality,"segment_count",&count)||count!=display||
       !snapshot_u64(src,quality,"source_segment_count",&source_count)||source_count!=source||
       !snapshot_u64(src,quality,"translation_segment_count",&translated_count)||translated_count!=translated||
       !snapshot_u64(src,readability,"output_segments",&read_count)||read_count!=display)goto invalid;
    size_t len=0;
    if(!vr_json_parse("{}",2U,2U,&out,error)||
       !vr_json_object_set_string(out,"srt_key",srt_key,strlen(srt_key),error)||
       !vr_json_object_set_string(out,"segments_key",seg_key,strlen(seg_key),error)||
       !(*export_ass?vr_json_object_set_string(out,"ass_key",ass_key,strlen(ass_key),error):
                     vr_json_object_set_null(out,"ass_key",error))||
       !vr_json_object_set_bool(out,"reused",true,error)||!vr_json_object_set_bool(out,"no_speech",false,error)||
       !vr_json_object_copy_value(out,"subtitle_quality",src,quality,error)||
       !vr_json_object_copy_value(out,"readability",src,readability,error)||
       !vr_json_object_set_u64(out,"cues",count,error)||!vr_json_object_set_u64(out,"aligned_cues",translated,error)||
       !vr_json_write(out,receipt,&len,error))goto done;
    if(len>VR_SNAPSHOT_RECEIPT_LIMIT)goto invalid;
    okay=true;goto done;
invalid:
    vr_error_set(error,VR_ERROR_CONFLICT,"current subtitle snapshot schema, counts or SRT timing differs");
done:
    if(!okay){free(*receipt);*receipt=NULL;}
    vr_json_document_free(out);vr_json_document_free(src);return okay;
}
bool vr_native_subtitle_finish_tx(vr_db_transaction *tx,const vr_native_subtitle_lease *lease,
    const char *receipt,bool silent,vr_error *error) {
    const char *job=lease->job_id,*task=lease->task_id;
    char gen[16];snprintf(gen,sizeof(gen),"%d",lease->generation);
    if(!srt_command(tx,"UPDATE subtitle_jobs SET status='succeeded',progress=100,error_message=NULL,"
       " request_json=jsonb_set(request_json,'{artifacts}',COALESCE(request_json->'artifacts','{}'::jsonb)||$5::jsonb),"
       " lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid"
       " AND operation_key=$3 AND lease_owner=$4::uuid::text AND status::text='running' AND lease_until>clock_timestamp()",
       5,(const char *const[]){job,task,lease->operation_key,lease->lease_token,silent?"{\"no_speech_detected\":true}":"{}"},true,error)||
       !srt_command(tx,"UPDATE vr2_jobs SET state='succeeded',result=$2::jsonb,last_error=NULL,lease_token=NULL,"
       " lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid AND lease_token=$3::uuid AND lease_until>clock_timestamp()",
       3,(const char *const[]){job,receipt,lease->lease_token},true,error)||
       !srt_command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.succeeded',jsonb_build_object('stage','subtitle','result',$3::jsonb))",
       3,(const char *const[]){lease->workflow_id,job,receipt},true,error)||
       !srt_command(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
       " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'render',$3::integer,'vr2:'||$1::uuid::text||':render:'||$3::text,'{}'::jsonb,5,'rust-v2')"
       " ON CONFLICT(operation_key) DO NOTHING",3,(const char *const[]){lease->workflow_id,task,gen},true,error)||
       !srt_command(tx,"UPDATE vr2_workflows SET current_stage='render',updated_at=now()"
       " WHERE id=$1::uuid AND state='running' AND current_stage='subtitle'",1,(const char *const[]){lease->workflow_id},true,error))return false;
    return true;
}

static bool complete_snapshot(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_db_transaction *tx,vr_error *error) {
    vr_db_result *row=NULL;bool okay=false,export_ass=false;
    char task[37],job[37],gen[16],srt[100],seg[100],ass[100],raw_sha[65],verified[65];
    snapshot_proof sp={0},tp={0},ap={0};char *receipt=NULL;
    if(!db||!root||!lease||!error||lease->generation<1||
       !memchr(lease->task_id,'\0',sizeof(lease->task_id))||!memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
       !memchr(lease->job_id,'\0',sizeof(lease->job_id))||!memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
       !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))||!uuid_text(lease->task_id)||
       !uuid_text(lease->workflow_id)||!uuid_text(lease->job_id)||!uuid_text(lease->lease_token)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid current subtitle snapshot lease");goto done;
    }
    if(getenv("VIDEOROLL_V2_DUBBING_BACKEND")&&!strcmp(getenv("VIDEOROLL_V2_DUBBING_BACKEND"),"index-echo"))goto conflict;
    for(size_t i=0;i<36U;++i){task[i]=(char)tolower((unsigned char)lease->task_id[i]);job[i]=(char)tolower((unsigned char)lease->job_id[i]);}
    task[36]='\0';job[36]='\0';
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    snprintf(srt,sizeof(srt),"v2/sub/%s/%s/subtitle.srt",task,job);
    snprintf(seg,sizeof(seg),"v2/sub/%s/%s/segments.json",task,job);
    snprintf(ass,sizeof(ass),"v2/sub/%s/%s/subtitle.ass",task,job);
    const char *p[]={task,lease->workflow_id,job,lease->lease_token,gen,lease->operation_key};
    bool atomic_recovery=tx!=NULL;
    if(!tx&&!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!srt_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND stopped_status IS NULL"
       " AND status NOT IN ('canceled','published','publishing') FOR UPDATE",1,p,&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid AND task_id=$1::uuid AND generation=$3::integer FOR UPDATE",
       3,(const char *const[]){task,p[1],gen},&row,error))goto done;
    vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT state,lease_token=$4::uuid,result->>'srt_key'=$7 AND result->>'segments_key'=$8"
       " AND (result->'ass_key'='null'::jsonb OR result->>'ass_key'=$9)"
       " AND result->'reused'='true'::jsonb AND result->'no_speech'='false'::jsonb"
       " AND jsonb_typeof(result->'subtitle_quality')='object' AND jsonb_typeof(result->'readability')='object'"
       " AND jsonb_typeof(result->'cues')='number' AND jsonb_typeof(result->'aligned_cues')='number'"
       " FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid"
       " AND generation=$5::integer AND operation_key=$6 AND stage='subtitle' FOR UPDATE",
       9,(const char *const[]){task,p[1],job,p[3],gen,p[5],srt,seg,ass},&row,error))goto done;
    const char *state=vr_db_result_value(row,0,0,NULL),*token=vr_db_result_value(row,0,1,NULL),*same=vr_db_result_value(row,0,2,NULL);
    bool replay=state&&!strcmp(state,"succeeded")&&same&&!strcmp(same,"t");
    bool running=state&&!strcmp(state,"running")&&token&&!strcmp(token,"t");
    vr_db_result_free(row);row=NULL;
    if(replay) {
        if(!srt_row(tx,"SELECT id FROM vr2_jobs WHERE workflow_id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer"
           " AND stage='render' AND operation_key='vr2:'||$1::uuid::text||':render:'||$3::text",
           3,(const char *const[]){p[1],task,gen},&row,error))goto done;
        vr_db_result_free(row);row=NULL;okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
    }
    if(!running)goto conflict;
    if(!snapshot_live(tx,p,error)||!vr_native_subtitle_render_policy(tx,p[1],error))goto done;
    if(!srt_row(tx,"SELECT a.sha256 FROM subtitle_jobs s JOIN LATERAL (SELECT storage_key,sha256 FROM assets"
       " WHERE task_id=$1::uuid AND kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE) a"
       " ON s.request_json#>>'{input,key}'=a.storage_key WHERE s.task_id=$1::uuid AND s.id=$2::uuid"
       " AND s.operation_key=$3 AND s.status::text='running' AND s.lease_owner=$4::uuid::text"
       " AND s.lease_until>clock_timestamp() AND s.request_json#>>'{input,type}'='storage' FOR UPDATE OF s",
       4,(const char *const[]){task,job,p[5],p[3]},&row,error))goto done;
    const char *sha=vr_db_result_value(row,0,0,NULL);
    if(!sha||strlen(sha)!=64U||strspn(sha,"0123456789abcdefABCDEF")!=64U)goto conflict;
    memcpy(raw_sha,sha,65U);vr_db_result_free(row);row=NULL;
    if(!srt_row(tx,"SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt'"
       " ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE",1,p,&row,error))goto done;
    const char *latest=vr_db_result_value(row,0,0,NULL);
    if(!latest||strcmp(latest,srt))goto conflict;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state='retained' AND task_id=$1::uuid FROM storage_workdirs"
       " WHERE path_key='v2/sub/'||$1::uuid::text FOR UPDATE",1,p,&row,error))goto done;
    if(vr_db_result_rows(row)>0U) {
        const char *retained=vr_db_result_value(row,0,0,NULL);if(!retained||strcmp(retained,"t"))goto conflict;
    }
    vr_db_result_free(row);row=NULL;
    if(!snapshot_registered(tx,root,p,seg,"segments_json",NULL,true,&sp,error)||
       !snapshot_registered(tx,root,p,srt,"subtitle_srt","srt",true,&tp,error)||
       !snapshot_receipt(&sp,&tp,raw_sha,srt,seg,ass,&export_ass,&receipt,error))goto done;
    if(export_ass&&!snapshot_registered(tx,root,p,ass,"subtitle_ass","ass",false,&ap,error))goto done;
    /* Another artifact lock/JSON parse can consume the lease or reveal
     * changed bytes. Keep ledger locks until all proofs and settlement commit. */
    if(!snapshot_live(tx,p,error)||
       !srt_identity(root,seg,sp.sha,sp.bytes,verified,error)||
       !srt_identity(root,srt,tp.sha,tp.bytes,verified,error)||
       (export_ass&&!srt_identity(root,ass,ap.sha,ap.bytes,verified,error))||
       !snapshot_live(tx,p,error))goto done;
    if(atomic_recovery) {
        bool paused=false;
        if(!one_bool(tx,"SELECT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause'"
                         " AND value_json->'paused'='true'::jsonb)",&paused,error))goto done;
        if(paused)goto conflict;
    }
    if(!vr_native_subtitle_finish_tx(tx,lease,receipt,false,error))goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"current subtitle snapshot completion proof changed or unsupported");
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    free(sp.data);free(tp.data);free(ap.data);free(receipt);return okay;
}

bool vr_native_subtitle_complete_snapshot(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_error *error) {
    return complete_snapshot(db,root,lease,NULL,error);
}

bool vr_native_subtitle_snapshot_tick(vr_db_pool *db,const char *root,const char *task,
    const char *workflow,unsigned seconds,bool *settled,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_native_subtitle_lease lease;
    bool claimed=false;
    if(!settled||!root||!*root){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle snapshot arguments");return false;
    }
    *settled=false;
    if(!subtitle_claim(db,task,workflow,seconds,&lease,&claimed,&tx,NULL,NULL,error))return false;
    if(!claimed)return true;
    *settled=complete_snapshot(db,root,&lease,tx,error);
    return *settled;
}
