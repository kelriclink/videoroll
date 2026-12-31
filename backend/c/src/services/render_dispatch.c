#define _POSIX_C_SOURCE 200809L
#include "videoroll/render_dispatch.h"
#include "videoroll/error_policy.h"
#include "local_render.h"
#include "render_input.h"

#include <errno.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PAUSED_SQL "COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)"
#define LEASE_MATCH "id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND lease_token=$4::uuid" \
    " AND generation=$5::integer AND stage='render' AND state='running' AND lease_until>clock_timestamp()"

typedef struct {
    vr_db_pool *db;
    vr_native_stage_lease lease;
    unsigned seconds;
    struct timespec checked;
    bool paused,stale,db_failed,reconciliation_required;
    vr_error heartbeat_error;
} dispatch_guard;

static int bounded_setting(const char *key,int fallback,int low,int high) {
    const char *text=getenv(key);
    if (!text||!*text||strpbrk(text,"\n\r\t ")) return fallback;
    char *end;
    errno=0;
    long n=strtol(text,&end,10);
    if (errno||*end) return fallback;
    return n<low?low:n>high?high:(int)n;
}

int vr_render_slot_limit(void) {
    return bounded_setting("VIDEOROLL_V2_RENDER_SLOTS",1,1,6);
}

static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *error) {
    vr_db_result *r=NULL;
    if (!vr_db_transaction_query(tx,sql,n,p,&r,error)) {vr_render_database_error(error);return false;}
    vr_db_result_free(r);return true;
}

static bool exactly_one(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *error) {
    vr_db_result *r=NULL;
    if (!vr_db_transaction_query(tx,sql,n,p,&r,error)) {vr_render_database_error(error);return false;}
    bool yes=vr_db_result_rows(r)==1U;
    vr_db_result_free(r);
    if (!yes) vr_error_set(error,VR_ERROR_CONFLICT,"render registration or lease changed");
    return yes;
}

static bool claim(dispatch_guard *g,const char *task,const char *flow,bool *claimed,vr_error *error) {
    static const char sql[]=
        "WITH candidate AS (SELECT j.id,j.state old_state,j.lease_until old_until FROM vr2_jobs j"
        " JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id AND w.generation=j.generation"
        " JOIN tasks t ON t.id=j.task_id LEFT JOIN LATERAL (SELECT duration_ms FROM assets a"
        " WHERE a.task_id=t.id AND a.kind='video_raw' ORDER BY a.created_at DESC,a.id DESC LIMIT 1) media ON true"
        " WHERE ($1::uuid IS NULL OR (j.task_id=$1::uuid AND j.workflow_id=$2::uuid))"
        " AND j.stage='render' AND w.current_stage='render' AND w.state='running' AND t.runtime_owner='rust'"
        " AND t.stopped_status IS NULL AND t.status<>'canceled' AND j.attempts<j.max_attempts"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND ((j.state='pending' AND j.available_at<=now()) OR (j.state='running'"
        " AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))"
        " AND (SELECT count(*) FROM vr2_jobs x JOIN vr2_workflows f ON f.id=x.workflow_id"
        " WHERE x.id<>j.id AND x.state='running' AND x.lease_until>clock_timestamp() AND f.state='running'"
        " AND f.generation=x.generation AND (x.stage='render' OR (x.stage='dubbing'"
        " AND x.result->'local_render_ready'='true'::jsonb)))<$3::bigint"
        " ORDER BY t.priority DESC,j.available_at+LEAST(1200::numeric,GREATEST(0::numeric,COALESCE("
        " CASE WHEN jsonb_typeof(j.result->'estimated_render_seconds')='number'"
        " THEN (j.result->>'estimated_render_seconds')::numeric END,"
        " COALESCE(NULLIF(media.duration_ms,0),$4::bigint)::numeric/2500)))::double precision*interval '1 second',"
        " j.created_at,j.id FOR UPDATE OF j SKIP LOCKED LIMIT 1),"
        " claimed AS (UPDATE vr2_jobs j SET state='running',lease_token=gen_random_uuid(),"
        " lease_until=clock_timestamp()+$5::bigint*interval '1 second',attempts=j.attempts+1,"
        " started_at=COALESCE(j.started_at,now()),updated_at=now(),result=COALESCE(j.result,'{}'::jsonb)-'render_progress'"
        " FROM candidate c WHERE j.id=c.id RETURNING j.id,j.workflow_id,j.task_id,j.lease_token,"
        " j.generation,j.operation_key,j.attempts,j.max_attempts,c.old_state,c.old_until),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object('stage','render',"
        " 'attempts',attempts,'previous_state',old_state,'previous_lease_until',old_until,"
        " 'lease_token',lease_token,'boot_id',NULL,'host',NULL) FROM claimed)"
        " SELECT id::text,workflow_id::text,task_id::text,lease_token::text,generation::text,operation_key,"
        " attempts::text,max_attempts::text FROM claimed";
    char slots[16],duration[16],seconds[16];
    snprintf(slots,sizeof(slots),"%d",vr_render_slot_limit());
    snprintf(duration,sizeof(duration),"%d",bounded_setting("VIDEOROLL_V2_DUBBING_LONG_MINUTES",30,5,240)*60000);
    snprintf(seconds,sizeof(seconds),"%u",g->seconds);
    const char *params[]={task,flow,slots,duration,seconds};
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    bool okay=false;
    *claimed=false;
    if (!vr_db_transaction_begin(g->db,&tx,error)||
        !vr_db_transaction_query(tx,"SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,error)) goto done;
    const char *locked=vr_db_result_value(r,0,0,NULL);
    if (!locked||strcmp(locked,"t")) goto commit;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,"SELECT " PAUSED_SQL,0,NULL,&r,error)) goto done;
    const char *paused=vr_db_result_value(r,0,0,NULL);
    if (!paused||strcmp(paused,"f")) goto commit;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,sql,5,params,&r,error)) goto done;
    if (vr_db_result_rows(r)==1U) {
        vr_native_stage_lease *lease=&g->lease;
        char *const uuid[]={lease->job_id,lease->workflow_id,lease->task_id,lease->lease_token};
        for (size_t i=0;i<4;++i) {
            const char *v=vr_db_result_value(r,0,i,NULL);
            if (!v||strlen(v)!=36U) goto invalid;
            memcpy(uuid[i],v,37U);
        }
        const char *operation=vr_db_result_value(r,0,5,NULL);
        if (!operation||strlen(operation)>=sizeof(lease->operation_key)) goto invalid;
        memcpy(lease->operation_key,operation,strlen(operation)+1U);
        /* Values are non-null, DB-typed signed 32-bit integers. */
        lease->generation=(int32_t)strtol(vr_db_result_value(r,0,4,NULL),NULL,10);
        lease->attempts=(int32_t)strtol(vr_db_result_value(r,0,6,NULL),NULL,10);
        lease->max_attempts=(int32_t)strtol(vr_db_result_value(r,0,7,NULL),NULL,10);
        *claimed=true;
    }
commit:
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid render claim receipt");
done:
    vr_db_result_free(r);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

static bool check_lease(dispatch_guard *g,bool force,vr_error *error) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)!=0) {
        g->db_failed=true;
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"render lease clock unavailable");return false;
    }
    if (!force&&g->checked.tv_sec&&now.tv_sec-g->checked.tv_sec<5) return true;
    char gen[16],seconds[16];
    snprintf(gen,sizeof(gen),"%d",g->lease.generation);
    snprintf(seconds,sizeof(seconds),"%u",g->seconds);
    const char *p[]={g->lease.job_id,g->lease.workflow_id,g->lease.task_id,g->lease.lease_token,gen,seconds};
    static const char sql[]="WITH gate AS (SELECT " PAUSED_SQL " paused),"
        " beat AS (UPDATE vr2_jobs j SET lease_until=clock_timestamp()+$6::bigint*interval '1 second',updated_at=now()"
        " WHERE " LEASE_MATCH " AND NOT (SELECT paused FROM gate)"
        " AND EXISTS(SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
        " WHERE t.id=j.task_id AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.status<>'canceled'"
        " AND w.id=j.workflow_id AND w.state='running' AND w.generation=j.generation AND w.current_stage=j.stage"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation))"
        " RETURNING j.id) SELECT paused,EXISTS(SELECT 1 FROM beat) FROM gate";
    vr_db_result *r=NULL;
    if (!vr_db_query_params(g->db,sql,6,p,&r,error)) {
        /* The media layer may replace its callback error on unwind. */
        vr_render_database_error(error);g->heartbeat_error=*error;return false;
    }
    const char *pvalue=vr_db_result_value(r,0,0,NULL),*held=vr_db_result_value(r,0,1,NULL);
    g->paused=pvalue&&!strcmp(pvalue,"t");
    g->stale=!g->paused&&(!held||strcmp(held,"t"));
    vr_db_result_free(r);
    if (g->paused||g->stale) {
        vr_error_set(error,VR_ERROR_CONFLICT,g->paused?"render paused":"render lease no longer held");return false;
    }
    g->checked=now;return true;
}

static bool check_io(void *context,vr_error *error) {return check_lease(context,false,error);}

static bool lock_job(vr_db_transaction *tx,const char *const p[],vr_error *error) {
    return exactly_one(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND stopped_status IS NULL AND status<>'canceled' FOR UPDATE",1,&p[2],error)&&
        exactly_one(tx,"SELECT w.id FROM vr2_workflows w WHERE w.id=$1::uuid AND w.task_id=$2::uuid"
        " AND w.state='running' AND w.current_stage='render' AND w.generation=$3::integer"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=w.task_id AND newer.generation>w.generation) FOR UPDATE",
        3,(const char *const[]){p[1],p[2],p[4]},error)&&
        exactly_one(tx,"SELECT id FROM vr2_jobs WHERE " LEASE_MATCH " FOR UPDATE",5,p,error);
}

/* Claim debits attempts. Refund only the still-current lease, atomically with
 * its event; failed fencing or uncertain settlement must never be replayed. */
static bool return_job(dispatch_guard *g,vr_error_action action,vr_error *error) {
    vr_db_transaction *tx=NULL;
    char gen[16];snprintf(gen,sizeof(gen),"%d",g->lease.generation);
    const char *delay=g->paused||action==VR_ACTION_RETURN?"0":action==VR_ACTION_BACKOFF?"5":
        action==VR_ACTION_PAUSE?"300":"30";
    const char *kind=g->paused?"job.global_paused":action==VR_ACTION_PAUSE?"job.storage_paused":"job.deferred";
    const char *p[]={g->lease.job_id,g->lease.workflow_id,g->lease.task_id,g->lease.lease_token,gen,delay,kind};
    if (!vr_db_transaction_begin(g->db,&tx,error)) return false;
    if (!lock_job(tx,p,error)||!exactly_one(tx,
        "WITH paused AS (UPDATE vr2_jobs SET state='pending',lease_token=NULL,lease_until=NULL,"
        " attempts=GREATEST(0,attempts-1),available_at=now()+$6::int*interval '1 second',updated_at=now() WHERE " LEASE_MATCH " RETURNING id,workflow_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,$7,jsonb_build_object('stage','render','reason',NULL)"
        " FROM paused RETURNING id",7,p,error)) {vr_db_transaction_rollback(tx);return false;}
    return vr_db_transaction_commit(tx,error);
}

static bool deterministic_ticket(const char *job,char ticket[37],vr_error *error) {
    static const unsigned char oid[16]={0x6b,0xa7,0xb8,0x12,0x9d,0xad,0x11,0xd1,0x80,0xb4,0x00,0xc0,0x4f,0xd4,0x30,0xc8};
    static const char label[]="VideoRoll-v2-remote-render:";
    static const char hex[]="0123456789abcdef";
    unsigned char name[sizeof(oid)+sizeof(label)-1U+36U],hash[EVP_MAX_MD_SIZE];
    unsigned int length;
    memcpy(name,oid,sizeof(oid));
    memcpy(name+sizeof(oid),label,sizeof(label)-1U);
    memcpy(name+sizeof(oid)+sizeof(label)-1U,job,36U);
    if (EVP_Digest(name,sizeof(name),hash,&length,EVP_sha1(),NULL)!=1||length!=20U) {
        vr_error_set(error,VR_ERROR_INTERNAL,"render execution ID generation failed");return false;
    }
    hash[6]=(unsigned char)((hash[6]&0x0fU)|0x50U);
    hash[8]=(unsigned char)((hash[8]&0x3fU)|0x80U);
    size_t pos=0;
    for (size_t i=0;i<16U;++i) {
        if (i==4U||i==6U||i==8U||i==10U) ticket[pos++]='-';
        ticket[pos++]=hex[hash[i]>>4U];ticket[pos++]=hex[hash[i]&15U];
    }
    ticket[pos]='\0';return true;
}

bool vr_register_workflow_asset(vr_db_transaction *tx,const vr_native_stage_lease *lease,const char *kind,
    const char *key,const char *sha,uint64_t size,vr_error *error) {
    char bytes[32];
    snprintf(bytes,sizeof(bytes),"%" PRIu64,size);
    const char *p[]={key,sha,bytes,lease->task_id,kind};
    return exactly_one(tx,"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " SELECT $1,$2,$3::bigint,'live',now()+interval '2 days' WHERE NOT EXISTS(SELECT 1 FROM assets"
        " WHERE storage_key=$1 AND ((sha256 IS NOT NULL AND sha256<>$2) OR (size_bytes IS NOT NULL AND size_bytes<>$3::bigint)))"
        " ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST(storage_objects.retain_until,EXCLUDED.retain_until)"
        " WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=EXCLUDED.checksum_sha256"
        " AND storage_objects.size_bytes=EXCLUDED.size_bytes RETURNING storage_key",3,p,error)&&
        command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'workflow',$2::uuid,$3) ON CONFLICT DO NOTHING",3,
        (const char *const[]){key,lease->workflow_id,kind},error)&&
        command(tx,"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        " SELECT gen_random_uuid(),$4::uuid,$5::asset_kind,$1,$2,$3::bigint WHERE NOT EXISTS(SELECT 1 FROM assets"
        " WHERE task_id=$4::uuid AND kind=$5::asset_kind AND storage_key=$1)",5,p,error);
}

static bool register_ass(vr_db_transaction *tx,const vr_native_stage_lease *lease,const char *key,
    const char *sha,uint64_t size,const char *language,vr_error *error) {
    char generation[16];
    snprintf(generation,sizeof(generation),"%d",lease->generation);
    return vr_register_workflow_asset(tx,lease,"subtitle_ass",key,sha,size,error)&&
        command(tx,"INSERT INTO subtitles(id,task_id,version,format,language,storage_key)"
        " SELECT gen_random_uuid(),$1::uuid,$2::integer,'ass',$4,$3 WHERE NOT EXISTS(SELECT 1 FROM subtitles"
        " WHERE task_id=$1::uuid AND version=$2::integer AND format='ass' AND storage_key=$3)",4,
        (const char *const[]){lease->task_id,generation,key,language},error)&&
        command(tx,"UPDATE tasks SET status='subtitle_ready',updated_at=now() WHERE id=$1::uuid"
        " AND status IN ('created','ingested','downloaded','audio_extracted','asr_done','translated')",1,
        (const char *const[]){lease->task_id},error);
}

static bool settlement_gate(dispatch_guard *g,vr_db_transaction *tx,const vr_config *config,
    const char *const p[],const vr_render_input *input,vr_error *error) {
    vr_db_result *r=NULL;
    if (!lock_job(tx,p,error)||!vr_render_input_recheck(tx,config,&g->lease,input,error)) return false;
    if (!vr_db_transaction_query(tx,"SELECT " PAUSED_SQL,0,NULL,&r,error)) {vr_render_database_error(error);return false;}
    const char *pause=vr_db_result_value(r,0,0,NULL);
    g->paused=pause&&!strcmp(pause,"t");
    bool okay=pause&&!strcmp(pause,"f");
    vr_db_result_free(r);
    if (!okay) vr_error_set(error,g->paused?VR_ERROR_CONFLICT:VR_ERROR_UNAVAILABLE,"render settlement paused or unavailable");
    return okay;
}

/* Consume the settlement transaction when the canonical leaf cannot be
 * trusted. Unknown is visible as needs_review and isn't claimed again. */
static bool reconcile_subtitle(dispatch_guard *g,vr_db_transaction **tx,const char *const p[],
    const vr_render_input *input,const vr_render_subtitle *subtitle,vr_error *error) {
    static const char message[]="render ASS requires reconciliation; canonical file was left untouched";
    char size[32];snprintf(size,sizeof(size),"%zu",input->script_size);
    const char *params[]={p[0],p[1],p[2],p[3],p[4],message,subtitle->key,subtitle->digest,
        size,subtitle->reconciliation_reason};
    g->reconciliation_required=true;
    if (!exactly_one(*tx,
        "WITH held AS (UPDATE vr2_jobs SET state='unknown',lease_token=NULL,lease_until=NULL,"
        " last_error=$6,updated_at=now() WHERE " LEASE_MATCH " AND NOT " PAUSED_SQL " RETURNING id,workflow_id,attempts),"
        " flow AS (UPDATE vr2_workflows w SET state='unknown',last_error=$6,updated_at=now()"
        " FROM held WHERE w.id=held.workflow_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'render.subtitle_reconciliation_required',"
        " jsonb_build_object('stage','render','reason',$10::text,'storage_key',$7::text,"
        " 'expected_sha256',$8::text,'expected_size_bytes',$9::bigint,'attempts',attempts) FROM held RETURNING id",
        10,params,error)) return false;
    bool committed=vr_db_transaction_commit(*tx,error);*tx=NULL;
    if (!committed) {g->db_failed=true;return false;}
    vr_error_set(error,VR_ERROR_CONFLICT,message);
    return false;
}

static bool settle_generated_subtitle(dispatch_guard *g,vr_db_transaction **tx,const vr_config *config,
    const char *const p[],const vr_render_input *input,vr_render_subtitle *subtitle,
    vr_storage_new_file **file,vr_error *error) {
    if (!input->script) return true;
    if (!subtitle->reconciliation_reason&&subtitle->existing.fd>=0&&
        !vr_render_asset_unchanged(config,&subtitle->existing,error))
        subtitle->reconciliation_reason="identity_changed_before_settlement";
    if (!subtitle->reconciliation_reason&&subtitle->stream&&
        !vr_storage_new_stream_publish(&subtitle->stream,file,NULL,error)) {
        if (error->code!=VR_ERROR_CONFLICT) return false;
        /* EEXIST after the precheck: inspect the winning leaf inside the
         * settlement fence. If identical, even local encoding used exactly
         * these bytes via its private stream. */
        if (!vr_render_subtitle_verify_existing(config,input,subtitle,NULL,NULL,error)) return false;
        if (!subtitle->reconciliation_reason&&(subtitle->existing.fd<0||
            !vr_render_asset_unchanged(config,&subtitle->existing,error)))
            subtitle->reconciliation_reason="identity_changed_before_settlement";
    }
    if (subtitle->reconciliation_reason) return reconcile_subtitle(g,tx,p,input,subtitle,error);
    return register_ass(*tx,&g->lease,subtitle->key,subtitle->digest,input->script_size,input->language.db,error);
}

static bool dispatch(dispatch_guard *g,const vr_config *config,const vr_render_input *input,
    vr_render_subtitle *subtitle,vr_error *error) {
    const vr_native_stage_lease *lease=&g->lease;
    const vr_render_asset *prepared=&input->assets[VR_RENDER_PREPARED];
    char generation[16],ticket[37],desired[37];
    vr_storage_new_file *file=NULL;
    vr_db_result *r=NULL;
    vr_db_transaction *tx=NULL;
    bool okay=false,keep=false;
    snprintf(generation,sizeof(generation),"%d",lease->generation);
    if (!deterministic_ticket(lease->job_id,desired,error)) goto done;
    const char *p[]={lease->job_id,lease->workflow_id,lease->task_id,lease->lease_token,generation,ticket};
    if (!check_lease(g,true,error)) goto done;
    if (!vr_db_transaction_begin(g->db,&tx,error)) {vr_render_database_error(error);goto done;}
    if (!settlement_gate(g,tx,config,p,input,error)||
        !settle_generated_subtitle(g,&tx,config,p,input,subtitle,&file,error)) goto done;
    if (prepared->fd>=0&&!register_ass(tx,lease,prepared->key,prepared->digest,
        (uint64_t)prepared->identity.st_size,input->language.db,error)) goto done;
    if (!vr_db_transaction_query(tx,
        "INSERT INTO render_executions(id,job_id,task_id,workflow_id,state,attempt,runtime_engine,render_spec)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,$4::uuid,'queued',0,'rust-v2',jsonb_build_object('native_render_profile',$5::jsonb))"
        " ON CONFLICT(job_id) WHERE runtime_engine='rust-v2' DO UPDATE SET updated_at=now()"
        " WHERE render_executions.state IN ('queued','running','uploading') AND render_executions.task_id=EXCLUDED.task_id"
        " AND render_executions.workflow_id=EXCLUDED.workflow_id RETURNING id::text",5,
        (const char *const[]){desired,lease->job_id,lease->task_id,lease->workflow_id,input->profile.json},&r,error)) {
        vr_render_database_error(error);goto done;
    }
    const char *id=vr_db_result_value(r,0,0,NULL);
    if (!id||strlen(id)!=36U) {vr_error_set(error,VR_ERROR_CONFLICT,"remote render cannot revive a terminal execution");goto done;}
    memcpy(ticket,id,37U);vr_db_result_free(r);r=NULL;
    if (!exactly_one(tx,"WITH waiting AS (UPDATE vr2_jobs SET state='awaiting',external_ticket=$6,lease_token=NULL,"
        " lease_until=NULL,updated_at=now() WHERE " LEASE_MATCH " AND NOT " PAUSED_SQL " RETURNING id,workflow_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) SELECT gen_random_uuid(),workflow_id,id,"
        " 'job.awaiting',jsonb_build_object('ticket',$6::text) FROM waiting RETURNING id",6,p,error)) goto done;
    /* COMMIT can succeed even when the connection dies before the reply.
     * A subsequent tick must never remove a possibly committed artifact. */
    keep=true;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    if (!okay) g->db_failed=true;
done:
    vr_db_result_free(r);
    if (tx&&!vr_db_transaction_rollback_checked(tx)) {keep=true;g->db_failed=true;}
    if (file) (void)vr_storage_new_file_finish(file,keep,NULL);
    return okay;
}

static void report_progress(void *context,const vr_local_render_progress *progress) {
    dispatch_guard *g=context;
    char frame[32],fps[32],speed[32],encoded[32],duration[32];
    snprintf(frame,sizeof(frame),"%" PRId64,progress->frame);
    snprintf(fps,sizeof(fps),"%.6f",progress->fps);
    snprintf(speed,sizeof(speed),"%.6f",progress->speed);
    snprintf(encoded,sizeof(encoded),"%.6f",progress->seconds);
    snprintf(duration,sizeof(duration),"%.6f",progress->duration);
    vr_db_result *r=NULL;
    vr_error ignored;
    (void)vr_db_query_params(g->db,"WITH held AS (SELECT id FROM operation_inbox WHERE id=$1::uuid"
        " AND lease_token=$2::uuid AND status='running' AND lease_until>clock_timestamp() FOR UPDATE SKIP LOCKED)"
        " UPDATE operation_inbox SET result_json=COALESCE(result_json,'{}'::jsonb)||jsonb_build_object('render_progress',"
        " jsonb_build_object('frame',$3::bigint,'fps',$4::double precision,'speed',$5::double precision,"
        " 'encoded_seconds',$6::double precision,'duration_seconds',$7::double precision,"
        " 'progress',CASE WHEN $7::double precision>0 THEN LEAST(99,$6::double precision/$7::double precision*100) ELSE 0 END,"
        " 'eta_seconds',CASE WHEN $5::double precision>0 AND $7::double precision>0"
        " THEN round(GREATEST(0,$7::double precision-$6::double precision)/$5::double precision) END,"
        " 'operation',$8::text,'observed_at',clock_timestamp())) WHERE id IN(SELECT id FROM held)",8,
        (const char *const[]){g->lease.job_id,g->lease.lease_token,frame,fps,speed,encoded,duration,progress->operation},&r,&ignored);
    vr_db_result_free(r);
}

static bool settle_local(dispatch_guard *g,const vr_config *config,const vr_render_input *input,
    vr_render_subtitle *subtitle,vr_local_render_output *out,vr_error *error) {
    const vr_native_stage_lease *lease=&g->lease;
    vr_db_transaction *tx=NULL;
    vr_storage_new_file *ass_file=NULL,*video_file=NULL;
    bool okay=false,keep=false;
    char generation[16],bytes[32];
    const char *key=out?(out->stream?out->key:out->existing.key):NULL;
    const char *metrics=out&&out->metrics[0]?out->metrics:NULL;
    if (out&&(!key||!out->size||!out->digest[0])) {
        vr_error_set(error,VR_ERROR_INTERNAL,"local render output receipt incomplete");return false;
    }
    snprintf(generation,sizeof(generation),"%d",lease->generation);
    snprintf(bytes,sizeof(bytes),"%" PRIu64,out?out->size:0);
    const char *p[]={lease->job_id,lease->workflow_id,lease->task_id,lease->lease_token,generation,
        key,out?out->digest:NULL,bytes,metrics,out&&out->reused?"true":"false"};
    if (!check_lease(g,true,error)) goto done;
    if (!vr_db_transaction_begin(g->db,&tx,error)) {vr_render_database_error(error);goto done;}
    if (!settlement_gate(g,tx,config,p,input,error)||
        (out&&out->existing.fd>=0&&!vr_render_asset_unchanged(config,&out->existing,error))||
        !settle_generated_subtitle(g,&tx,config,p,input,subtitle,&ass_file,error)) goto done;
    if (!vr_register_workflow_asset(tx,lease,"video_final",key,out->digest,out->size,error)||
        (out->stream&&!vr_storage_new_stream_publish(&out->stream,&video_file,NULL,error))) goto done;
    if (!command(tx,"UPDATE tasks SET status='rendered',updated_at=now() WHERE id=$1::uuid"
        " AND status IN ('created','ingested','downloaded','audio_extracted','asr_done','translated','subtitle_ready')",
        1,&p[2],error)) goto done;
    if (!exactly_one(tx,"WITH completed AS (UPDATE vr2_jobs SET state='succeeded',"
        " result=jsonb_strip_nulls(jsonb_build_object('storage_key',$6::text,'sha256',$7::text,'size_bytes',$8::bigint,"
        " 'reused',CASE WHEN $10::bool THEN true END))||CASE WHEN $9::jsonb IS NOT NULL"
        " THEN jsonb_build_object('render_metrics',$9::jsonb) ELSE '{}'::jsonb END,"
        " last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE " LEASE_MATCH " AND NOT " PAUSED_SQL " RETURNING id,workflow_id,result)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage','render','result',result)"
        " FROM completed RETURNING id",10,p,error)) goto done;
    if (!exactly_one(tx,"WITH next AS (UPDATE vr2_workflows SET current_stage=CASE WHEN"
        " configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb"
        " THEN 'publish' ELSE 'dubbing' END,updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND generation=$3::integer AND state='running' AND current_stage='render' RETURNING id,current_stage),"
        " inserted AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine) SELECT gen_random_uuid(),id,$2::uuid,current_stage,$3::integer,"
        " 'vr2:'||id::text||':'||current_stage||':'||$3::integer::text,'{}'::jsonb,"
        " CASE WHEN current_stage='publish' THEN 1 ELSE 5 END,'rust-v2' FROM next ON CONFLICT(operation_key) DO NOTHING)"
        " SELECT id FROM next",3,(const char *const[]){lease->workflow_id,lease->task_id,generation},error)) goto done;
    keep=true;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    if (!okay) g->db_failed=true;
done:
    if (tx&&!vr_db_transaction_rollback_checked(tx)) {keep=true;g->db_failed=true;}
    if (ass_file) (void)vr_storage_new_file_finish(ass_file,keep,NULL);
    if (video_file) (void)vr_storage_new_file_finish(video_file,keep,NULL);
    return okay;
}

static bool render_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool remote,bool *completed,vr_error *error) {
    *completed=false;
    vr_error_clear(error);
    if (config->remote_renderer_enabled!=remote||config->worker_gateway||((task==NULL)!=(workflow==NULL))) {
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"render tick requires native scheduling and VIDEOROLL_V2_REMOTE_RENDER=%s",
                     remote?"true":"false");
        return false;
    }
    dispatch_guard g={.db=db,.seconds=config->job_lease_seconds};
    bool claimed=false;
    if (!claim(&g,task,workflow,&claimed,error)||!claimed) return error->code==VR_ERROR_NONE;
    vr_render_input input;
    vr_render_subtitle subtitle={.existing.fd=-1};
    bool okay=vr_render_input_load(db,config,&g.lease,check_io,&g,&input,error);
    if (okay&&input.script) okay=check_lease(&g,true,error)&&
        vr_render_subtitle_prepare(config,&g.lease,&input,check_io,&g,&subtitle,error);
    if (okay&&remote) okay=dispatch(&g,config,&input,&subtitle,error);
    if (okay&&!remote) {
        if (subtitle.reconciliation_reason) okay=settle_local(&g,config,&input,&subtitle,NULL,error);
        else {
            vr_local_render_output output;
            okay=vr_local_render_run(config,&g.lease,&input,&subtitle,check_io,report_progress,&g,&output,error)&&
                settle_local(&g,config,&input,&subtitle,&output,error);
            vr_local_render_free(&output);
        }
    }
    vr_render_subtitle_free(&subtitle);
    vr_render_input_free(&input);
    if (okay) {*completed=true;return true;}
    if (g.db_failed||g.stale||g.reconciliation_required||vr_error_requires_reconciliation(error)) return false;
    if (g.heartbeat_error.code!=VR_ERROR_NONE) *error=g.heartbeat_error;
    vr_error original=*error;
    if (g.paused) return return_job(&g,VR_ACTION_RETURN,error);
    if (!vr_error_consumes_attempt(&original)&&original.code!=VR_ERROR_NONE) {
        if (!return_job(&g,vr_error_policy(&original),error)) return false;
        *error=original;return false;
    }
    if (!check_lease(&g,true,error)) {
        if (g.paused) return return_job(&g,VR_ACTION_RETURN,error);
        if (g.heartbeat_error.code!=VR_ERROR_NONE&&return_job(&g,vr_error_policy(&g.heartbeat_error),error))
            *error=g.heartbeat_error;
        return false;
    }
    /* Return the attempt failure for CLI diagnostics after durable retry
     * bookkeeping. SQL/connection errors are never classified as media. */
    if (!vr_native_render_fail(db,&g.lease,original.message[0]?original.message:"render attempt failed",error)) return false;
    *error=original;return false;
}

bool vr_render_dispatch_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *dispatched,vr_error *error) {
    return render_tick(db,config,task,workflow,true,dispatched,error);
}

bool vr_render_local_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *rendered,vr_error *error) {
    return render_tick(db,config,task,workflow,false,rendered,error);
}
