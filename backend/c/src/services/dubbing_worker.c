#define _GNU_SOURCE
#include "dubbing_private.h"
#include "dubbing_local.h"
#include "dubbing_skip.h"
#include "dubbing_timeline.h"

/* P2 has its own lease. While P1 renders (or waits at Publish), the primary
 * cursor is not the dubbing stage. Do not widen the gate for Echo. */
#define DUB_STAGE "(w.current_stage='dubbing' OR (w.current_stage IN ('render','publish')" \
    " AND w.configuration->'parallel_youdub'='true'::jsonb))"
#include "videoroll/download_reuse.h"
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Only the long-lived inference role registers. Never advertise skip-only
 * processes or one-off ticks. Observation must not change job outcomes. */
static _Thread_local char worker_id[37];
void vr_dubbing_observe(vr_db_pool *db,const char *state,const char *job,int error_code) {
    static const char sql[] =
        "WITH identity AS (SELECT COALESCE(NULLIF($1,''),gen_random_uuid()::text) id),"
        " prune AS (DELETE FROM app_settings WHERE $1='' AND key LIKE 'runtime:dubbing:%'"
        " AND updated_at<now()-interval '1 day')"
        " INSERT INTO app_settings AS s(key,value_json,updated_at)"
        " SELECT 'runtime:dubbing:'||id,jsonb_build_object('worker_id',id,'role','dubbing-worker',"
        " 'hostname',$2::text,'pid',$3::int,'started_at',now(),'last_heartbeat_at',now(),'ttl_seconds',15,"
        " 'last_successful_poll_at',CASE WHEN $4 IN ('idle','busy') THEN now() END,"
        " 'state',$4::text,'current_job_id',$5::text,'last_error',NULLIF($6,'0')),now() FROM identity"
        " ON CONFLICT(key) DO UPDATE SET updated_at=now(),value_json=excluded.value_json||"
        " jsonb_build_object('started_at',s.value_json->'started_at','last_successful_poll_at',"
        " CASE WHEN $4='idle' OR ($4='busy' AND s.value_json->>'current_job_id' IS DISTINCT FROM $5)"
        " THEN to_jsonb(now()) ELSE s.value_json->'last_successful_poll_at' END) RETURNING value_json->>'worker_id'";
    char host[256]={0},pid[24],code[24];
    if (gethostname(host,sizeof(host)-1)) strcpy(host,"unknown");
    snprintf(pid,sizeof(pid),"%ld",(long)getpid());
    snprintf(code,sizeof(code),"%d",error_code);
    const char *p[]={worker_id,host,pid,state,job,code};
    vr_error e={0};vr_db_result *r=NULL;vr_db_transaction *tx=NULL;
    if (!vr_db_transaction_begin(db,&tx,&e) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='250ms'",0,NULL,&r,&e)) goto failed;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,sql,6,p,&r,&e) || vr_db_result_rows(r)!=1) goto failed;
    const char *id=vr_db_result_value(r,0,0,NULL);
    if (!id || strlen(id)!=36U) goto failed;
    memcpy(worker_id,id,sizeof(worker_id));
    vr_db_result_free(r);
    if (!vr_db_transaction_commit(tx,&e)) fprintf(stderr,"dubbing-worker heartbeat commit failed\n");
    return;
failed:
    vr_db_result_free(r);
    if (tx) vr_db_transaction_rollback(tx);
    fprintf(stderr,"dubbing-worker heartbeat failed (code %d)\n",(int)e.code);
}

/* UUIDv5 in the OID namespace used by the Rust bridge and renderer. */
static bool named_id(const char *label,const char *id,char out[37],vr_error *error) {
    unsigned char name[128]={0x6b,0xa7,0xb8,0x12,0x9d,0xad,0x11,0xd1,0x80,0xb4,0,0xc0,0x4f,0xd4,0x30,0xc8};
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned length;
    int n=snprintf((char *)name+16,sizeof(name)-16,"VideoRoll-v2-%s:%s",label,id);
    if (n<0||(size_t)n>=sizeof(name)-16||EVP_Digest(name,16+(size_t)n,hash,&length,EVP_sha1(),NULL)!=1||length!=20) {
        vr_error_set(error,VR_ERROR_INTERNAL,"cannot derive dubbing identity");return false;
    }
    hash[6]=(unsigned char)((hash[6]&15U)|0x50U);
    hash[8]=(unsigned char)((hash[8]&63U)|0x80U);
    size_t at=0;
    for (size_t i=0;i<16;++i) {
        if (i==4||i==6||i==8||i==10) out[at++]='-';
        snprintf(out+at,3,"%02x",(unsigned)hash[i]);at+=2;
    }
    return true;
}

static bool claim(vr_dubbing *d,const char *task,const char *flow,bool *claimed,vr_error *error) {
    static const char sql[]=
        "WITH slots AS (SELECT x.id,x.stage,x.state='running' AND x.lease_until>clock_timestamp() busy,"
        " COALESCE(x.result->'local_render_ready'='true',false) ready FROM vr2_jobs x"
        " JOIN vr2_workflows f ON f.id=x.workflow_id AND f.generation=x.generation AND f.state='running'"
        " WHERE x.stage IN ('render','dubbing') AND x.state IN ('pending','running')),"
        " candidate AS (SELECT j.id,j.state prior,j.lease_until old_until FROM vr2_jobs j"
        " JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id AND w.generation=j.generation"
        " JOIN tasks t ON t.id=j.task_id WHERE ($1::uuid IS NULL OR t.id=$1::uuid)"
        " AND ($2::uuid IS NULL OR w.id=$2::uuid) AND t.runtime_owner='rust'"
        " AND ($1::uuid IS NOT NULL OR (w.configuration->'parallel_youdub'='true'::jsonb"
        " AND NOT w.configuration ? 'post_publish_p2'))"
        " AND t.stopped_status IS NULL AND t.status NOT IN ('canceled','failed','published','publishing')"
        " AND w.state='running' AND " DUB_STAGE " AND j.stage='dubbing' AND j.attempts<j.max_attempts"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)"
        " AND NOT COALESCE(w.configuration->'parallel_echo'='true',false)"
        " AND COALESCE(w.configuration#>>'{dubbing,provider}',w.configuration#>>'{dubbing,tts_provider}','voxcpm2')='voxcpm2'"
        " AND COALESCE(CASE WHEN jsonb_typeof(w.configuration#>'{dubbing,enabled}')='boolean'"
        " THEN w.configuration#>'{dubbing,enabled}' END,CASE WHEN jsonb_typeof(w.configuration->'auto_dub_p2')='boolean'"
        " THEN w.configuration->'auto_dub_p2' END,(SELECT value_json->'auto_dub_p2' FROM app_settings"
        " WHERE key='subtitle.auto_profile'))='true'::jsonb"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs s WHERE s.workflow_id=w.id AND s.stage='subtitle'"
        " AND s.state='succeeded' AND s.result->'no_speech'='true'::jsonb)"
        " AND (SELECT storage_key LIKE 'v2/subtitles/'||t.id::text||'/%' OR"
        " storage_key LIKE 'v2/sub/'||t.id::text||'/%/subtitle.srt' FROM assets WHERE task_id=t.id"
        " AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1) AND j.external_ticket IS NULL"
        " AND NOT EXISTS(SELECT 1 FROM vr2_dubbing_runs WHERE job_id=j.id)"
        " AND ((j.state='pending' AND j.available_at<=now()) OR (j.state='running'"
        " AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp()))) AND " DUB_UNPAUSED
        " AND CASE WHEN j.result->'local_render_ready'='true'::jsonb THEN"
        " EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='video_final')"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs r WHERE r.workflow_id=w.id AND r.stage='render' AND r.state<>'succeeded')"
        " AND (SELECT count(*) FROM slots WHERE id<>j.id AND busy AND (stage='render' OR ready))<$4::int"
        " ELSE NOT EXISTS(SELECT 1 FROM slots WHERE id<>j.id AND stage='dubbing' AND busy AND NOT ready)"
        /* Bound audio waiting for P1 without blocking its render-only consumers. */
        " AND (SELECT count(*) FROM slots WHERE stage='dubbing' AND ready)<GREATEST(4,2*$4::int) END"
        " ORDER BY j.available_at,j.id FOR UPDATE OF j SKIP LOCKED LIMIT 1),"
        " taken AS (UPDATE vr2_jobs j SET state='running',lease_token=gen_random_uuid(),attempts=attempts+1,"
        " lease_until=clock_timestamp()+$3::int*interval '1 second',started_at=COALESCE(started_at,now()),updated_at=now(),"
        " result=COALESCE(result,'{}'::jsonb)-'dubbing_progress'-'dubbing_cpu_ready'-'render_progress'"
        " FROM candidate c WHERE c.id=j.id RETURNING j.*,c.prior,c.old_until),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) SELECT gen_random_uuid(),"
        " workflow_id,id,'job.claimed',jsonb_build_object('stage',stage,'attempts',attempts,'previous_state',prior,"
        " 'previous_lease_until',old_until,'lease_token',lease_token,'host',NULL,'boot_id',NULL) FROM taken)"
        " SELECT id,workflow_id,task_id,lease_token,generation,operation_key,attempts,max_attempts,COALESCE(result->'local_render_ready'='true',false) FROM taken";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool ok=false;
    char seconds[16];snprintf(seconds,sizeof(seconds),"%u",d->config->job_lease_seconds);
    if (!vr_db_transaction_begin(d->db,&tx,error)||!vr_db_transaction_query(tx,
        "SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&row,error)) goto done;
    if (!strcmp(vr_db_result_value(row,0,0,NULL),"t")) {
        vr_db_result_free(row);row=NULL;
        char slots[16];snprintf(slots,sizeof(slots),"%d",vr_render_slot_limit());
        if (!vr_db_transaction_query(tx,sql,4,(const char *[]){task,flow,seconds,slots},&row,error)) goto done;
        if (vr_db_result_rows(row)) {
            vr_native_stage_lease *l=&d->lease;
            char *ids[]={l->job_id,l->workflow_id,l->task_id,l->lease_token};
            for (size_t i=0;i<4;++i) {
                const char *v=vr_db_result_value(row,0,i,NULL);
                if (!v||strlen(v)!=36) goto invalid;
                memcpy(ids[i],v,37);d->params[i]=ids[i];
            }
            const char *key=vr_db_result_value(row,0,5,NULL);
            if (!key||strlen(key)>=sizeof(l->operation_key)) goto invalid;
            strcpy(l->operation_key,key);
            l->generation=atoi(vr_db_result_value(row,0,4,NULL));
            l->attempts=atoi(vr_db_result_value(row,0,6,NULL));
            l->max_attempts=atoi(vr_db_result_value(row,0,7,NULL));
            snprintf(d->generation,sizeof(d->generation),"%d",l->generation);d->params[4]=d->generation;
            d->local_ready=!strcmp(vr_db_result_value(row,0,8,NULL),"t");
            *claimed=true;
        }
    }
    ok=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid dubbing claim");
done:
    if (tx) vr_db_transaction_rollback(tx);
    vr_db_result_free(row);return ok;
}

bool vr_dub_renew(vr_dubbing *d,vr_error *error) {
    vr_db_result *row=NULL;
    char seconds[16];snprintf(seconds,sizeof(seconds),"%u",d->config->job_lease_seconds);
    const char *p[]={d->params[0],d->params[1],d->params[2],d->params[3],d->params[4],seconds};
    bool ok=vr_db_query_params(d->db,
        "UPDATE vr2_jobs j SET lease_until=clock_timestamp()+$6::int*interval '1 second',updated_at=now()"
        " WHERE " DUB_LEASE " AND " DUB_UNPAUSED
        " AND EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id WHERE w.id=j.workflow_id"
        " AND t.id=j.task_id AND w.generation=j.generation AND " DUB_STAGE " AND w.state='running'"
        " AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.status NOT IN ('canceled','failed','published','publishing')"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)) RETURNING id",
        6,p,&row,error);
    if (ok&&vr_db_result_rows(row)!=1) {
        vr_error_set(error,VR_ERROR_CONFLICT,"dubbing paused or lease lost");ok=false;
    }
    vr_db_result_free(row);
    if (!ok) d->lost=true;
    else if (*worker_id) vr_dubbing_observe(d->db,"busy",d->lease.job_id,0);
    return ok;
}

bool vr_dub_guard(void *context,vr_error *error) {
    vr_dubbing *d=context;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"dubbing clock unavailable");return false;
    }
    if (d->heartbeat==now.tv_sec) return !d->lost;
    d->heartbeat=now.tv_sec;
    return vr_dub_renew(d,error);
}

bool vr_dub_one(vr_db_transaction *tx,const char *sql,int n,const char *const *params,vr_error *error) {
    vr_db_result *row=NULL;
    if (!vr_db_transaction_query(tx,sql,n,params,&row,error)) return false;
    bool ok=vr_db_result_rows(row)==1;
    vr_db_result_free(row);
    if (!ok) vr_error_set(error,VR_ERROR_CONFLICT,"dubbing lease or immutable evidence differs");
    return ok;
}

bool vr_dub_lock(vr_dubbing *d,vr_db_transaction *tx,vr_error *error) {
    const char **p=d->params;
    return vr_dub_one(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND stopped_status IS NULL"
        " AND status NOT IN ('canceled','failed','published','publishing') FOR UPDATE",1,p+2,error)&&
        vr_dub_one(tx,"SELECT id FROM vr2_workflows w WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::int"
        " AND state='running' AND " DUB_STAGE " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n"
        " WHERE n.task_id=w.task_id AND n.generation>w.generation) FOR UPDATE",3,(const char *[]){p[1],p[2],p[4]},error)&&
        vr_dub_one(tx,"SELECT id FROM vr2_jobs WHERE " DUB_LEASE " AND " DUB_UNPAUSED " FOR UPDATE",5,p,error)&&
        vr_dub_one(tx,"SELECT 1 WHERE (SELECT storage_key=$2 AND sha256=$3 AND size_bytes=$4::bigint"
        " FROM assets WHERE task_id=$1::uuid AND kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1)"
        " AND (SELECT storage_key=$5 AND sha256=$6 AND size_bytes=$7::bigint FROM assets WHERE task_id=$1::uuid"
        " AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1)",7,
        (const char *[]){p[2],d->video.key,d->video.digest,d->video_size,d->srt.key,d->srt.digest,d->srt_size},error)&&
        vr_render_asset_unchanged(d->config,&d->video,error)&&vr_render_asset_unchanged(d->config,&d->srt,error);
}

/* Limit this adapter to fixed, task-owned subtitles. A canonical subtitle.srt
 * requires primary-only synthesis from the registered segments.json. */
static bool sources(vr_dubbing *d,vr_db_result **row,vr_error *error) {
    /* Transaction results own their PGresult independently. Release the
     * connection before hashing inputs, waiting for the GPU or renewing. */
    vr_db_transaction *tx=NULL;
    if (!vr_db_transaction_begin(d->db,&tx,error)) return false;
    if (!vr_db_transaction_query(tx,
        "SELECT v.storage_key,v.sha256,v.size_bytes,s.storage_key,s.sha256,s.size_bytes,w.configuration,"
        " (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') FROM vr2_workflows w"
        " CROSS JOIN LATERAL (SELECT * FROM assets WHERE task_id=w.task_id AND kind='video_raw'"
        " ORDER BY created_at DESC,id DESC LIMIT 1) v"
        " CROSS JOIN LATERAL (SELECT * FROM assets WHERE task_id=w.task_id AND kind='subtitle_srt'"
        " ORDER BY created_at DESC,id DESC LIMIT 1) s WHERE w.id=$1::uuid AND w.task_id=$2::uuid"
        " AND (v.storage_key LIKE 'v2/raw/'||w.task_id::text||'/%' OR v.storage_key LIKE 'raw/'||w.task_id::text||'/%')"
        " AND (s.storage_key LIKE 'v2/subtitles/'||w.task_id::text||'/%'"
        " OR s.storage_key LIKE 'v2/sub/'||w.task_id::text||'/%/subtitle.srt')"
        " AND COALESCE(w.configuration#>>'{manual_dub_request,source_video_key}',v.storage_key)=v.storage_key"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs j WHERE j.workflow_id=w.id AND stage='subtitle' AND state='succeeded'"
        " AND j.result->>'srt_key'<>s.storage_key)",2,d->params+1,row,error)) {
        vr_db_transaction_rollback(tx);return false;
    }
    if (!vr_db_transaction_commit(tx,error)) return false;
    if (vr_db_result_rows(*row)!=1) {
        vr_error_set(error,VR_ERROR_CONFLICT,"expected task-owned raw video and fixed translated SRT");return false;
    }
    d->video_size=vr_db_result_value(*row,0,2,NULL);
    d->srt_size=vr_db_result_value(*row,0,5,NULL);
    vr_render_asset *a[]={&d->video,&d->srt};
    for (size_t i=0;i<2;++i) {
        a[i]->key=vr_db_result_value(*row,0,3*i,NULL);a[i]->digest=vr_db_result_value(*row,0,3*i+1,NULL);
        if (!vr_render_asset_verify(d->config,a[i],i?d->srt_size:d->video_size,true,vr_dub_guard,d,error)) return false;
    }
    const char *saved=vr_db_result_value(*row,0,7,NULL),*flow=vr_db_result_value(*row,0,6,NULL);
    if (d->srt.identity.st_size<10) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid source SRT");return false;}
    return vr_probe_video_dimensions_controlled(d->config->ffprobe_binary,d->video.fd,d->dimensions,vr_dub_guard,d,error)&&
        vr_dispatch_profile_resolve(saved,flow,NULL,&d->profile,error)&&vr_render_font_scales(saved,flow,d->scales,error);
}

/* The pin survives a crash, configuration changes and render enqueue failures.
 * Only old pins without a local render profile select remote P2. */
static bool prepare_pin(vr_dubbing *d,vr_error *error) {
    const char *root=d->config->youdub_runtime;
    bool regular,nonempty;
    size_t n;
    snprintf(d->pin_key,sizeof(d->pin_key),".videoroll-source-pins/%s.json",d->native);
    if (!vr_storage_probe_leaf(root,d->pin_key,&d->pinned,&regular,&nonempty,error)) return false;
    if (d->pinned&&!vr_storage_read_file(root,d->pin_key,65536,&d->pin,&n,error)) return false;
    if (d->pinned&&strlen(d->pin)!=n) {vr_error_set(error,VR_ERROR_CONFLICT,"invalid source pin");return false;}
    if (!vr_dub_timeline(d,error)) return false;
    char scale[16];snprintf(scale,sizeof(scale),"%u",d->scales[0]);
    vr_db_result *row=NULL;
    if (!vr_db_query_params(d->db,
        "WITH base AS (SELECT jsonb_build_object('schema',1,'native_id',$1::uuid,'video_key',$2::text,"
        " 'video_sha256',$3::text,'srt_key',$4::text,'srt_sha256',$5::text)||$9::jsonb b,$6::jsonb old)"
        " SELECT b||jsonb_build_object('tts_provider','voxcpm2','local_render_profile',$7::jsonb,'local_font_scale',$8::int),"
        " old IS NOT NULL AND NOT old ? 'local_render_profile' FROM base WHERE old IS NULL OR ("
        " old-'local_render_profile'-'local_font_scale'-'tts_provider'=b AND COALESCE(old->>'tts_provider','voxcpm2')='voxcpm2'"
        " AND (NOT old ? 'local_render_profile' OR (jsonb_typeof(old->'local_render_profile')='object'"
        " AND jsonb_typeof(old->'local_font_scale')='number')))",9,
        (const char *[]){d->native,d->video.key,d->video.digest,d->srt.key,d->srt.digest,d->pin,d->profile.json,scale,d->tts_proof?d->tts_proof:"{}"},&row,error)) return false;
    if (vr_db_result_rows(row)) {
        d->remote=!strcmp(vr_db_result_value(row,0,1,NULL),"t");
        if (!d->pinned) d->pin=strdup(vr_db_result_value(row,0,0,NULL));
    }
    bool valid=vr_db_result_rows(row)==1&&d->pin&&(!d->remote||d->config->remote_renderer_enabled);
    vr_db_result_free(row);
    if (!valid) vr_error_set(error,VR_ERROR_CONFLICT,"YouDub source pin or render mode differs");
    return valid;
}

/* Use the same gate before scheduling a new branch and before consuming it. */
bool vr_dubbing_runtime_ready(const vr_config *config) {
    if (!config) return false;
    const char *root=config->youdub_runtime;
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    const char *shared=getenv("YOUDUB_SHARED_RUNTIME_DIR");
    if(!shared||!*shared)shared="/DATA/youdub-runtime";
    struct stat st;
    if (backend&&strcmp(backend,"youdub")) return false;
    if (config->worker_gateway||!root||root[0]!='/'||!root[1]||!strcmp(root,shared)||
        !config->youdub_python||!*config->youdub_python||!config->youdub_bridge||!*config->youdub_bridge||
        !config->ffprobe_binary||!config->ffmpeg_binary||!config->storage_root||config->job_lease_seconds<5||
        stat(root,&st)||!S_ISDIR(st.st_mode)) return false;
    char *resolved=realpath(root,NULL);
    char *storage=realpath(config->storage_root,NULL);
    bool isolated=resolved&&storage&&!strcmp(root,resolved)&&strcmp(resolved,storage);
    free(storage);free(resolved);
    return isolated;
}

static bool run_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *handed_off,vr_error *error) {
    *handed_off=false;vr_error_clear(error);
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if (backend&&!strcmp(backend,"index-echo")) return true;
    /* Disabled and silent ordinary workflows need no model. This path
     * only writes the skipped receipt and enqueues the publish stage. */
    if (!config->worker_gateway&&(!backend||!strcmp(backend,"youdub"))) {
        if (!vr_dubbing_skip_tick(db,task,workflow,handed_off,error)) return false;
        if (*handed_off) return true;
    }
    if (!vr_dubbing_runtime_ready(config)) {
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"canonical isolated YouDub runtime required");return false;
    }
    vr_dubbing d={.db=db,.config=config,.video.fd=-1,.srt.fd=-1};
    bool claimed=false;
    if (!claim(&d,task,workflow,&claimed,error)) return false;
    if (!claimed) return true;
    if (*worker_id) vr_dubbing_observe(db,"busy",d.lease.job_id,0);
    vr_db_result *row=NULL;
    yyjson_doc *result=NULL;
    bool ok=named_id("YouDub",d.lease.workflow_id,d.native,error)&&named_id("remote-render",d.lease.job_id,d.ticket,error)&&
        sources(&d,&row,error)&&prepare_pin(&d,error)&&vr_dub_bridge(&d,&result,error)&&
        (d.local_ready?vr_dub_local(&d,yyjson_doc_get_root(result),error):
                       vr_dub_handoff(&d,yyjson_doc_get_root(result),error));
    if (d.tts_path) unlink(d.tts_path);
    free(d.tts_path);free(d.tts_proof);
    yyjson_doc_free(result);vr_db_result_free(row);free(d.profile.json);free(d.pin);free(d.progress);
    if (d.video.fd>=0) close(d.video.fd);
    if (d.srt.fd>=0) close(d.srt.fd);
    if (ok) *handed_off=true;
    else if (!d.lost) {
        /* An uncertain commit or lost lease cannot authorize a retry write. */
        vr_error cause=*error;
        if (vr_dub_renew(&d,error)&&vr_native_dubbing_fail(db,&d.lease,cause.message,error)) *error=cause;
    }
    return ok;
}

bool vr_dubbing_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *handed_off,vr_error *error) {
    if (!task||!workflow) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dubbing tick requires task and workflow");return false;
    }
    return run_tick(db,config,task,workflow,handed_off,error);
}

bool vr_dubbing_resident_tick(vr_db_pool *db,const vr_config *config,bool *worked,vr_error *error) {
    return run_tick(db,config,NULL,NULL,worked,error);
}
