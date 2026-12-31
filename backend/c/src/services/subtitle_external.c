#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_external.h"
#include "subtitle_external_ledger.h"
#include "local_render.h"
#include "subtitle_asr_worker.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool audio(vr_subtitle_execution *s,int *fd,uint64_t *size,vr_error *error){
    vr_storage_new_stream *stream=NULL;
    const char *task=s->lease.task_id,*job=s->lease.job_id;
    char key[144],name[96],sha[65];
    if(!vr_subtitle_audio_reuse(s,fd,size,error))return false;
    if(*fd>=0){vr_subtitle_log(s,VR_SUBTITLE_LOG_AUDIO_REUSED);return true;}
    vr_subtitle_log(s,VR_SUBTITLE_LOG_EXTRACT);
    snprintf(key,sizeof(key),"work/%s/audio.wav",task);
    bool okay=vr_storage_new_stream_begin(s->config->storage_root,key,&stream,error);
    if(okay){
        int writer=vr_storage_new_stream_fd(stream);
        okay=vr_extract_subtitle_wav(s->config,s->profile.raw.fd,writer,vr_subtitle_guard,s,error)&&
            vr_storage_fd_sha256_controlled(writer,sha,size,vr_subtitle_guard,s,error)&&
            vr_storage_new_stream_sync(stream,error);
    }
    if(okay){
        snprintf(name,sizeof(name),"audio_%.16s_%.8s%.4s.wav",sha,job,job+9);
        snprintf(key,sizeof(key),"work/%s/%s",task,name);
        okay=vr_storage_new_stream_name(stream,name,error)&&vr_subtitle_audio_publish(s,&stream,key,sha,*size,fd,error);
    }
    if(stream){vr_error ignored={0};(void)vr_storage_new_stream_abort(&stream,&ignored);}
    if(okay)vr_subtitle_log(s,VR_SUBTITLE_LOG_AUDIO_READY);
    return okay;
}

static bool recognize(vr_subtitle_execution *s,const vr_video_probe *probe,vr_asr_overlap_cue **rows,
    size_t *count,char **language,vr_error *error){
    if(s->profile.youtube){
        if(!vr_subtitle_preferred_captions(s,probe->duration_seconds,rows,count,language,error))return false;
        if(*count)return true;
    }
    if(!probe->has_audio)return true;
    if(s->profile.captions_only){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"YouTube captions unavailable and fallback profile is not configured");return false;
    }
    int wav=-1;uint64_t size=0;
    const vr_external_whisper *p=&s->profile.provider;
    /* Resolve the queue before the runtime creates p->local. CUDA v1 only
     * accepts index 0; OpenVINO defaults to GPU in local_asr_plan. */
    const char *ov=yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(s->profile.settings),"openvino_device"));
    const char *device=p->backend==VR_ASR_CUDA?"cuda:0":p->backend==VR_ASR_OV?(ov?ov:"GPU"):NULL;
    if(device&&!vr_subtitle_cooldown(s->db,"local ASR device",device,NULL,0,0,error))return false;
    bool ok=audio(s,&wav,&size,error)&&vr_asr_windows(s,wav,size,probe->duration_seconds,rows,count,language,error);
    if(!ok&&device&&error->code==VR_ERROR_UNAVAILABLE&&
       (!strcmp(error->message,"cuda_gpu_not_ready")||!strcmp(error->message,"local ASR inference failed")))
        (void)vr_subtitle_cooldown(s->db,"local ASR device",device,NULL,60,0,error);
    if(wav>=0)close(wav);
    return ok;
}

static bool settle_failure(vr_subtitle_execution *s,bool translating,vr_error *error){
    if(s->stale){vr_error_clear(error);return true;}
    /* Leave a recoverable lease on database failure or unknown commit outcome. */
    if(s->db_failed||s->commit_uncertain||error->db_fault!=VR_DB_FAULT_NONE)return false;
    if(s->paused)return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_GLOBAL_PAUSE,error);
    if(error->code==VR_ERROR_LOCK_BUSY)
        return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_ASR_ADMISSION,error);
    if(error->code==VR_ERROR_RATE_LIMITED&&error->retry_after_seconds)
        return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_PROVIDER,error);
    if(error->code==VR_ERROR_UNAVAILABLE){
        if(!strcmp(error->message,"cuda_gpu_not_ready"))
            return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_GPU,error);
        if(!strcmp(error->message,VR_ASR_CONNECTION_ERROR)||error->system_errno==ETIMEDOUT||error->system_errno==ECONNREFUSED)
            return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_CONNECTION,error);
        if(strstr(error->message,"HTTP 429")||strstr(error->message,"HTTP 502")||
           strstr(error->message,"HTTP 503")||strstr(error->message,"HTTP 504"))
            return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_PROVIDER,error);
    }
    if(error->system_errno==ENOSPC||error->system_errno==EDQUOT)
        return vr_native_subtitle_defer(s->db,&s->lease,VR_SUBTITLE_DEFER_DISK,error);
    vr_subtitle_log(s,VR_SUBTITLE_LOG_FAILURE);
    vr_error original=*error;
    if((translating||!strncmp(original.message,"ASR ",4)||!strncmp(original.message,"external Whisper ",17))&&
       (original.code==VR_ERROR_UNAVAILABLE||original.code==VR_ERROR_INVALID_CONFIGURATION||original.code==VR_ERROR_INVALID_ARGUMENT))
        return vr_native_subtitle_scoped_fail(s->db,&s->lease,original.message,error);
    return vr_native_subtitle_fail(s->db,&s->lease,original.message[0]?original.message:"subtitle execution failed",error);
}

bool vr_subtitle_external_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *worked,vr_error *error){
    if(worked)*worked=false;
    if(!db||!config||!task||!workflow||!worked||!error||config->remote_renderer_enabled||config->worker_gateway){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"external subtitle tick requires a scoped local workflow");return false;
    }
    if(!vr_native_subtitle_snapshot_tick(db,config->storage_root,task,workflow,config->job_lease_seconds,worked,error))return false;
    if(*worked)return true;
    vr_subtitle_execution s={.db=db,.config=config,.profile={.task=task,.workflow=workflow,.config=config,.raw={.fd=-1}}};
    vr_video_probe probe={0};
    vr_asr_overlap_cue *rows=NULL,*translated=NULL;
    yyjson_doc *translation=NULL;
    vr_subtitle_output out={0};
    char *language=NULL;
    size_t count=0;
    bool claimed=false;
    bool okay=vr_native_subtitle_claim_external(db,task,workflow,config->job_lease_seconds,
        vr_external_subtitle_admit,&s.profile,&s.lease,&claimed,error);
    if(okay&&claimed){
        bool translating=false;
        *worked=true;
        okay=vr_subtitle_check(&s,true,error)&&vr_render_asset_verify(config,&s.profile.raw,s.profile.raw_size,
            true,vr_subtitle_guard,&s,error)&&vr_subtitle_mirror_start(&s,error);
        if(okay){
            vr_subtitle_log(&s,VR_SUBTITLE_LOG_START);
            okay=vr_probe_subtitle_media(config->ffprobe_binary,s.profile.raw.fd,&probe,vr_subtitle_guard,&s,error)&&
                recognize(&s,&probe,&rows,&count,&language,error);
            if(okay){
                okay=vr_subtitle_translate_rows(&s,rows,count,&translated,&translation,error);
                translating=!okay;
            }
            if(okay)okay=vr_subtitle_output_prepare(&s.profile,&s.lease,&probe,rows,translated,count,language,
                    yyjson_doc_get_root(translation),&out,error);
        }
        if(okay){
            vr_subtitle_log(&s,count?VR_SUBTITLE_LOG_OUTPUT:VR_SUBTITLE_LOG_NO_SPEECH);
            okay=vr_subtitle_publish_output(&s,&out,error);
        }
        if(!okay)okay=settle_failure(&s,translating,error);
    }
    yyjson_doc_free(translation);free(language);vr_asr_overlap_typed_free(rows,count);vr_asr_overlap_typed_free(translated,count);
    vr_subtitle_output_free(&out);vr_external_subtitle_profile_free(&s.profile);
    if(okay)vr_error_clear(error);
    return okay;
}

bool vr_subtitle_resident_tick(vr_db_pool *db,const vr_config *config,vr_subtitle_cursor *cursor,
    bool *worked,vr_error *error){
    enum { PAGE_SIZE=16 };
    static const char sql[]=
        "SELECT j.task_id::text,j.workflow_id::text,t.priority::text,j.available_at::text,j.created_at::text,j.id::text"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id"
        " JOIN tasks t ON t.id=j.task_id"
        " WHERE j.stage='subtitle' AND w.current_stage=j.stage AND w.generation=j.generation"
        " AND w.state='running' AND t.runtime_owner='rust' AND t.stopped_status IS NULL"
        " AND t.status NOT IN ('canceled','published','publishing') AND j.attempts<j.max_attempts"
        " AND NOT COALESCE(w.configuration->'parallel_echo'='true'::jsonb,false)"
        " AND NOT COALESCE(w.configuration->'parallel_youdub'='true'::jsonb,false)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=j.task_id AND newer.generation>w.generation)"
        " AND ((j.state='pending' AND j.available_at<=now()) OR"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now())))"
        " AND NOT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)"
        " AND ($4::uuid IS NULL OR t.priority<$1::int OR (t.priority=$1::int AND"
        " (j.available_at,j.created_at,j.id)>($2::timestamptz,$3::timestamptz,$4::uuid)))"
        " ORDER BY t.priority DESC,j.available_at,j.created_at,j.id LIMIT $5::int";
    if(worked)*worked=false;
    if(!db||!config||!cursor||!worked||!error){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid resident subtitle arguments");return false;
    }
    bool resumed=cursor->job_id[0]!='\0';
    char limit[16];snprintf(limit,sizeof(limit),"%d",PAGE_SIZE);
    const char *p[]={resumed?cursor->priority:NULL,resumed?cursor->available_at:NULL,
        resumed?cursor->created_at:NULL,resumed?cursor->job_id:NULL,limit};
    vr_db_result *page=NULL;
    if(!vr_db_query_params(db,sql,5,p,&page,error))return false;
    const size_t n=vr_db_result_rows(page);
    struct { char task[37], workflow[37]; } candidates[PAGE_SIZE];
    vr_subtitle_cursor next={0};
    bool ok=n<=PAGE_SIZE;
    for(size_t i=0;ok&&i<n;++i){
        size_t task_len,flow_len;
        const char *task=vr_db_result_value(page,i,0,&task_len);
        const char *flow=vr_db_result_value(page,i,1,&flow_len);
        ok=task&&task_len==36U&&flow&&flow_len==36U;
        if(ok){
            memcpy(candidates[i].task,task,37U);
            memcpy(candidates[i].workflow,flow,37U);
        }
    }
    if(ok&&n==PAGE_SIZE){
        char *dest[]={next.priority,next.available_at,next.created_at,next.job_id};
        const size_t cap[]={sizeof(next.priority),sizeof(next.available_at),sizeof(next.created_at),sizeof(next.job_id)};
        for(size_t k=0;k<4U;++k){
            size_t len;
            const char *val=vr_db_result_value(page,n-1U,k+2U,&len);
            if(!val||!len||len>=cap[k]){ok=false;break;}
            memcpy(dest[k],val,len+1U);
        }
    }
    /* A query result owns its pool connection until freed. A worker has
     * only one connection, which each scoped claim needs for its transaction. */
    vr_db_result_free(page);
    memset(cursor,0,sizeof(*cursor));
    if(!ok){
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid resident subtitle candidates");return false;
    }
    for(size_t i=0;i<n;++i){
        if(!vr_subtitle_external_tick(db,config,candidates[i].task,candidates[i].workflow,worked,error))return false;
        if(*worked)return true;
    }
    *cursor=next;
    return true;
}
