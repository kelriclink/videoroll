#define _POSIX_C_SOURCE 200809L
#include "videoroll/native_subtitle_lease.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
