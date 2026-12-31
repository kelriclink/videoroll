#define _POSIX_C_SOURCE 200809L
#include "render_input.h"
#include "videoroll/error_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/download_reuse.h"
#include "videoroll/json.h"
#include "videoroll/subtitle_ass_layout.h"
#include "videoroll/subtitle_srt_codec.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SUBTITLE_LIMIT (32U*1024U*1024U)

void vr_render_database_error(vr_error *error) {
    vr_error_mark_database(error);
    if (vr_error_is_database_failure(error))
        error->code=VR_ERROR_UNAVAILABLE;
}

/* Native per-generation results override the legacy task-wide asset list.
 * Return the receipt and chosen asset rows together so we can compare the
 * complete evidence under the task lock immediately before settlement. */
static bool read_inputs(vr_db_transaction *tx,const vr_native_stage_lease *lease,
    bool local,vr_db_result **row,vr_error *error) {
    static const char sql[]=
        "WITH flow AS (SELECT w.configuration c,j.task_id,s.result r,"
        " 'v2/sub/'||j.task_id::text||'/'||s.id::text||'/' sub,"
        " 'v2/render/'||j.task_id::text||'/'||j.id::text||'/subtitle-layout-v2.ass' prepared,"
        " (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') saved,"
        " (SELECT COALESCE(render_spec->'native_render_profile',CASE WHEN render_spec#>>'{request,native_profile_frozen}'='true'"
        " THEN render_spec#>'{request,render}' END) FROM render_executions"
        " WHERE job_id=j.id AND runtime_engine='rust-v2') frozen"
        " FROM vr2_workflows w JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=w.task_id AND j.generation=w.generation"
        " LEFT JOIN vr2_jobs s ON s.workflow_id=w.id AND s.task_id=w.task_id AND s.generation=w.generation"
        " AND s.stage='subtitle' AND s.state='succeeded'"
        " WHERE j.id=$1::uuid AND w.id=$2::uuid AND w.task_id=$3::uuid AND j.stage='render'"
        " AND j.state='running' AND j.lease_token=$4::uuid),"
        " receipts AS (SELECT flow.*,c ? 'after_render_publish' explicit,c ? 'subtitle_resume_plan' resume,"
        " r->'no_speech'='true' silent,r->>'srt_key'=sub||'subtitle.srt' native,"
        " (r->>'ass_key' IS NULL OR r->>'ass_key'=sub||'subtitle.ass') ass_valid,"
        " CASE WHEN c ? 'after_render_publish' THEN c->'after_render_input'"
        " WHEN c ? 'subtitle_resume_plan' THEN c#>'{subtitle_resume_plan,video}' END pin FROM flow),"
        " keys AS (SELECT b.*,CASE WHEN explicit OR resume THEN pin->>'key' END raw_key,"
        " CASE WHEN silent THEN NULL WHEN native THEN r->>'srt_key'"
        " WHEN NOT(explicit OR resume) THEN (SELECT storage_key FROM assets WHERE task_id=b.task_id"
        " AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1) END srt_key,"
        " CASE WHEN silent THEN NULL WHEN native THEN r->>'ass_key'"
        " WHEN NOT(explicit OR resume) THEN (SELECT storage_key FROM assets WHERE task_id=b.task_id"
        " AND kind='subtitle_ass' ORDER BY created_at DESC,id DESC LIMIT 1) END ass_key,"
        " CASE WHEN NOT COALESCE(silent,false) AND r->>'segments_key'=sub||'segments.json' THEN r->>'segments_key' END seg_key"
        " FROM receipts b)"
        " SELECT c,saved,frozen,r,a.storage_key,a.sha256,a.size_bytes,a.id,"
        " srt_key,srt.sha256,srt.size_bytes,srt.id,ass_key,ass.sha256,ass.size_bytes,ass.id,"
        " seg_key,seg.sha256,seg.size_bytes,seg.id,prep.storage_key,prep.sha256,prep.size_bytes,prep.id,"
        " final.storage_key,final.sha256,final.size_bytes,final.id,"
        " COALESCE(k.explicit OR k.resume,false),COALESCE(k.native,false),COALESCE(k.silent,false),"
        " (SELECT language FROM subtitles WHERE task_id=k.task_id AND format='srt'"
        " AND storage_key=k.srt_key ORDER BY version DESC,id DESC LIMIT 1)"
        " FROM keys k"
        " LEFT JOIN LATERAL (SELECT * FROM assets a WHERE a.task_id=k.task_id AND a.kind='video_raw'"
        " AND (NOT k.resume OR k.explicit OR a.storage_key=k.raw_key) ORDER BY a.created_at DESC,a.id DESC LIMIT 1) a ON true"
        " LEFT JOIN LATERAL (SELECT * FROM assets a WHERE a.task_id=k.task_id AND a.kind='subtitle_srt'"
        " AND a.storage_key=k.srt_key ORDER BY a.created_at DESC,a.id DESC LIMIT 1) srt ON true"
        " LEFT JOIN LATERAL (SELECT * FROM assets a WHERE a.task_id=k.task_id AND a.kind='subtitle_ass'"
        " AND a.storage_key=k.ass_key ORDER BY a.created_at DESC,a.id DESC LIMIT 1) ass ON true"
        " LEFT JOIN LATERAL (SELECT * FROM assets a WHERE a.task_id=k.task_id AND a.kind='segments_json'"
        " AND a.storage_key=k.seg_key ORDER BY a.created_at DESC,a.id DESC LIMIT 1) seg ON true"
        " LEFT JOIN LATERAL (SELECT * FROM assets WHERE task_id=k.task_id AND kind='subtitle_ass'"
        " AND storage_key=k.prepared ORDER BY created_at DESC,id DESC LIMIT 1) prep ON true"
        " LEFT JOIN LATERAL (SELECT * FROM assets a WHERE a.task_id=k.task_id AND a.kind='video_final'"
        " AND $5::boolean AND NOT(k.explicit OR k.resume OR k.c ? 'selective_retranslate'"
        " OR COALESCE(k.native,false) OR COALESCE(k.silent,false))"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1) final ON true"
        " WHERE (NOT(k.explicit OR k.resume) OR (a.storage_key=k.raw_key AND a.sha256=k.pin->>'sha256'))"
        " AND (NOT k.explicit OR k.silent OR k.native AND k.ass_valid)"
        " AND (NOT k.resume OR (k.native AND k.ass_valid AND NOT COALESCE(k.silent,false)"
        " AND k.r->'subtitle_resume_plan'=k.c->'subtitle_resume_plan'))"
        " AND (NOT COALESCE(k.native,false) OR k.ass_valid OR k.silent) LIMIT 2";
    bool okay=vr_db_transaction_query(tx,sql,5,(const char *const[]){lease->job_id,lease->workflow_id,
        lease->task_id,lease->lease_token,local?"true":"false"},row,error);
    if (!okay) vr_render_database_error(error);
    return okay;
}

static bool same_file(const struct stat *a,const struct stat *b) {
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}

bool vr_render_asset_verify(const vr_config *config,vr_render_asset *a,const char *size_text,
    bool pinned,vr_storage_digest_guard guard,void *context,vr_error *error) {
    if (!a->key) return true;
    uint64_t size=0,expected=0;
    struct stat after;
    if (pinned&&(!a->digest||!size_text)) goto mismatch;
    if ((a->digest&&strlen(a->digest)!=64)||(size_text&&!*size_text)) goto mismatch;
    for (const char *p=size_text;p&&*p;++p) {
        if (*p<'0'||*p>'9'||expected>(INT64_MAX-(uint64_t)(*p-'0'))/10U) goto mismatch;
        expected=expected*10U+(uint64_t)(*p-'0');
    }
    a->fd=vr_storage_open_file(config->storage_root,a->key,&size,error);
    if (a->fd<0) return false;
    if (!size||(size_text&&size!=expected)||fstat(a->fd,&a->identity)!=0) goto mismatch;
    if (!vr_storage_fd_sha256_controlled(a->fd,a->actual_digest,&size,guard,context,error)) return false;
    if ((!size_text||size==expected)&&(!a->digest||!strcmp(a->actual_digest,a->digest))&&
        fstat(a->fd,&after)==0&&same_file(&a->identity,&after)) return true;
mismatch:
    vr_error_set(error,VR_ERROR_CONFLICT,"render asset checksum or size changed");return false;
}

static bool subtitle_bytes(const vr_render_asset *a,char **out,size_t *n,vr_error *error) {
    *out=NULL;*n=0;
    if (a->fd<0||a->identity.st_size<=0||a->identity.st_size>SUBTITLE_LIMIT) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing or oversized render subtitle input");return false;
    }
    size_t length=(size_t)a->identity.st_size;
    char *data=malloc(length+1U);
    if (!data) {vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"render subtitle allocation failed");return false;}
    for (size_t pos=0;pos<length;) {
        ssize_t got=pread(a->fd,data+pos,length-pos,(off_t)pos);
        if (got<0&&errno==EINTR) continue;
        if (got<=0) {free(data);vr_error_set(error,VR_ERROR_CONFLICT,"render subtitle input changed");return false;}
        pos+=(size_t)got;
    }
    data[length]='\0';*out=data;*n=length;return true;
}

static bool generated_ass(const char *key,const char *task) {
    if (!key) return true;
    size_t prefix=!strncmp(key,"v2/sub/",7)?7U:!strncmp(key,"v2/render/",10)?10U:0U;
    return prefix&&strlen(key)>prefix+36U&&!strncmp(key+prefix,task,36U)&&key[prefix+36U]=='/';
}

static bool prepare_ass(const vr_config *config,const vr_native_stage_lease *lease,vr_render_input *input,
    const char *saved,const char *workflow,vr_storage_digest_guard guard,void *context,vr_error *error) {
    if (!input->profile.burn_in||input->assets[VR_RENDER_PREPARED].fd>=0) return true;
    vr_render_asset *raw=&input->assets[VR_RENDER_RAW],*segment=&input->assets[VR_RENDER_SEGMENTS];
    vr_render_asset *srt=&input->assets[VR_RENDER_SRT],*ass=&input->assets[VR_RENDER_ASS];
    vr_json_document *document=NULL;
    char *bytes=NULL,*cues=NULL;
    size_t length=0,cue_size=0;
    bool snapshot=false,okay=false;
    if (segment->fd>=0) {
        if (srt->fd<0) {vr_error_set(error,VR_ERROR_CONFLICT,"render subtitle receipt incomplete");goto done;}
        if (!subtitle_bytes(segment,&bytes,&length,error)||
            !vr_json_parse(bytes,length,SUBTITLE_LIMIT,&document,error)) goto done;
        snapshot=vr_json_object_get_value(document,vr_json_root_value(document),"render_display")!=NULL;
    }
    if (!snapshot) {
        if (!generated_ass(ass->key,lease->task_id)||srt->fd<0) {okay=true;goto done;}
        free(bytes);bytes=NULL;
        if (!subtitle_bytes(srt,&bytes,&length,error)||!vr_subtitle_parse_srt(bytes,length,&cues,&cue_size,error)) goto done;
    }
    uint32_t dimensions[2],scales[2];
    if (!vr_render_font_scales(saved,workflow,scales,error)||
        !vr_probe_video_dimensions_controlled(config->ffprobe_binary,raw->fd,dimensions,guard,context,error)) goto done;
    okay=snapshot?vr_subtitle_snapshot_ass(bytes,length,raw->actual_digest,dimensions,scales[0],scales[1],false,
        &input->script,&input->script_size,error):vr_subtitle_cues_ass(cues,cue_size,dimensions,scales[0],scales[1],false,
        &input->script,&input->script_size,error);
done:
    vr_json_document_free(document);free(bytes);free(cues);return okay;
}

bool vr_render_input_load(vr_db_pool *db,const vr_config *config,const vr_native_stage_lease *lease,
    vr_storage_digest_guard guard,void *context,vr_render_input *input,vr_error *error) {
    memset(input,0,sizeof(*input));
    for (size_t i=0;i<VR_RENDER_INPUTS;++i) input->assets[i].fd=-1;
    vr_db_transaction *tx=NULL;
    if (!vr_db_transaction_begin(db,&tx,error)) {vr_render_database_error(error);return false;}
    if (!read_inputs(tx,lease,!config->remote_renderer_enabled,&input->rows,error)) {vr_db_transaction_rollback(tx);return false;}
    if (!vr_db_transaction_commit(tx,error)) {vr_render_database_error(error);return false;}
    if (vr_db_result_rows(input->rows)!=1U) {
        vr_error_set(error,VR_ERROR_CONFLICT,"render asset selection is missing, ambiguous or superseded");return false;
    }
    const char *workflow=vr_db_result_value(input->rows,0,0,NULL),*saved=vr_db_result_value(input->rows,0,1,NULL);
    if (!vr_dispatch_profile_resolve(saved,workflow,vr_db_result_value(input->rows,0,2,NULL),&input->profile,error)) return false;
    const size_t receipt_offset=4U+VR_RENDER_INPUTS*4U;
    input->language=vr_subtitle_language_for(vr_db_result_value(input->rows,0,receipt_offset+3U,NULL));
    bool pinned_raw=!strcmp(vr_db_result_value(input->rows,0,receipt_offset,NULL),"t");
    bool current_subtitles=!strcmp(vr_db_result_value(input->rows,0,receipt_offset+1U,NULL),"t");
    for (size_t i=0;i<VR_RENDER_FINAL;++i) {
        if ((i==VR_RENDER_SEGMENTS||i==VR_RENDER_PREPARED)&&!input->profile.burn_in) continue;
        if ((i==VR_RENDER_ASS||i==VR_RENDER_SRT)&&!input->profile.burn_in&&!input->profile.soft_sub) continue;
        size_t offset=4U+i*4U;
        vr_render_asset *a=&input->assets[i];
        a->key=vr_db_result_value(input->rows,0,offset,NULL);
        a->digest=vr_db_result_value(input->rows,0,offset+1U,NULL);
        bool pinned=i==VR_RENDER_RAW?pinned_raw:i==VR_RENDER_SEGMENTS||i==VR_RENDER_PREPARED||
            current_subtitles;
        if (!vr_render_asset_verify(config,a,vr_db_result_value(input->rows,0,offset+2U,NULL),pinned,guard,context,error)) return false;
    }
    if (input->assets[VR_RENDER_RAW].fd<0 && (config->remote_renderer_enabled||input->assets[VR_RENDER_SEGMENTS].fd>=0||
        (input->assets[VR_RENDER_PREPARED].fd<0&&input->profile.burn_in&&input->assets[VR_RENDER_SRT].fd>=0&&
         generated_ass(input->assets[VR_RENDER_ASS].key,lease->task_id)))) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"render input video_raw asset missing");return false;
    }
    if (!prepare_ass(config,lease,input,saved,workflow,guard,context,error)) return false;
    if (!config->remote_renderer_enabled&&!input->profile.soft_sub&&!input->script&&input->assets[VR_RENDER_PREPARED].fd<0) {
        size_t offset=4U+VR_RENDER_FINAL*4U;
        vr_render_asset *final=&input->assets[VR_RENDER_FINAL];
        final->key=vr_db_result_value(input->rows,0,offset,NULL);
        final->digest=vr_db_result_value(input->rows,0,offset+1U,NULL);
    }
    return true;
}

bool vr_render_input_recheck(vr_db_transaction *tx,const vr_config *config,const vr_native_stage_lease *lease,
    const vr_render_input *input,vr_error *error) {
    vr_db_result *now=NULL;
    if (!read_inputs(tx,lease,!config->remote_renderer_enabled,&now,error)) return false;
    bool same=vr_db_result_rows(now)==1U&&vr_db_result_columns(now)==vr_db_result_columns(input->rows);
    for (size_t i=0;same&&i<vr_db_result_columns(now);++i) {
        if (!input->assets[VR_RENDER_FINAL].key&&i>=4U+VR_RENDER_FINAL*4U&&i<4U+VR_RENDER_INPUTS*4U) continue;
        const char *a=vr_db_result_value(now,0,i,NULL),*b=vr_db_result_value(input->rows,0,i,NULL);
        same=(!a&&!b)||(a&&b&&!strcmp(a,b));
    }
    vr_db_result_free(now);
    for (size_t i=0;same&&i<VR_RENDER_INPUTS;++i) {
        const vr_render_asset *a=&input->assets[i];
        if (a->fd<0) continue;
        same=vr_render_asset_unchanged(config,a,error);
    }
    if (!same) vr_error_set(error,VR_ERROR_CONFLICT,"render inputs changed before settlement");
    return same;
}

bool vr_render_asset_unchanged(const vr_config *config,const vr_render_asset *a,vr_error *error) {
    struct stat current;
    uint64_t size;
    int fd=vr_storage_open_file(config->storage_root,a->key,&size,error);
    bool same=fd>=0&&fstat(fd,&current)==0&&same_file(&current,&a->identity);
    if (fd>=0) close(fd);
    if (!same) vr_error_set(error,VR_ERROR_CONFLICT,"render asset changed before settlement");
    return same;
}

bool vr_render_subtitle_verify_existing(const vr_config *config,const vr_render_input *input,
    vr_render_subtitle *subtitle,vr_storage_digest_guard guard,void *context,vr_error *error) {
    /* Reject non-regular leaves without opening them. Only absence permits
     * creating a new file, via the no-replace storage stream. */
    bool exists,regular,nonempty;
    if (!vr_storage_probe_leaf(config->storage_root,subtitle->key,&exists,&regular,&nonempty,error)) {
        if (error->code!=VR_ERROR_INVALID_ARGUMENT) return false;
        subtitle->reconciliation_reason="unsafe_path";
    } else if (exists) {
        if (!regular||!nonempty) subtitle->reconciliation_reason="not_nonempty_regular_file";
        else {
            char size[32];snprintf(size,sizeof(size),"%zu",input->script_size);
            if (vr_render_asset_verify(config,&subtitle->existing,size,true,guard,context,error)) return true;
            if (error->code!=VR_ERROR_CONFLICT&&error->code!=VR_ERROR_INVALID_ARGUMENT&&
                error->code!=VR_ERROR_NOT_FOUND) return false;
            subtitle->reconciliation_reason="content_or_identity_mismatch";
        }
    }
    vr_error_clear(error);
    return true;
}

bool vr_render_subtitle_prepare(const vr_config *config,const vr_native_stage_lease *lease,
    const vr_render_input *input,vr_storage_digest_guard guard,void *context,
    vr_render_subtitle *subtitle,vr_error *error) {
    *subtitle=(vr_render_subtitle){.existing.fd=-1};
    if (!input->script) return true;
    snprintf(subtitle->key,sizeof(subtitle->key),"v2/render/%s/%s/subtitle-layout-v2.ass",
        lease->task_id,lease->job_id);
    unsigned char hash[32];
    if (!vr_crypto_sha256((const unsigned char *)input->script,input->script_size,hash)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"render subtitle SHA-256 failed");return false;
    }
    for (size_t i=0;i<sizeof(hash);++i) snprintf(subtitle->digest+i*2U,3U,"%02x",(unsigned)hash[i]);
    subtitle->existing.key=subtitle->key;
    subtitle->existing.digest=subtitle->digest;
    if (!vr_render_subtitle_verify_existing(config,input,subtitle,guard,context,error)) return false;
    if (subtitle->reconciliation_reason||subtitle->existing.fd>=0) return true;
    return vr_storage_new_stream_begin(config->storage_root,subtitle->key,&subtitle->stream,error)&&
        vr_storage_new_stream_write(subtitle->stream,input->script,input->script_size,error)&&
        vr_storage_new_stream_sync(subtitle->stream,error);
}

void vr_render_subtitle_free(vr_render_subtitle *subtitle) {
    (void)vr_storage_new_stream_abort(&subtitle->stream,NULL);
    if (subtitle->existing.fd>=0) close(subtitle->existing.fd);
}

void vr_render_input_free(vr_render_input *input) {
    for (size_t i=0;i<VR_RENDER_INPUTS;++i)
        if (input->assets[i].fd>=0) close(input->assets[i].fd);
    free(input->script);free(input->profile.json);vr_db_result_free(input->rows);
}
