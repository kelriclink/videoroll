#include "videoroll/render_subtitles.h"
#include "videoroll/crypto.h"
#include "videoroll/download_reuse.h"
#include "videoroll/storage.h"
#include "videoroll/subtitle_ass_layout.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SNAPSHOT_LIMIT (32U*1024U*1024U)

/* Read the receipt and the matching assets in a single database snapshot.
 * In particular a later, unrelated ASS must never override an SRT-only job. */
static const char render_input[] =
    "WITH source AS (SELECT t.id,w.configuration c,j.result r,j.id job,"
    " 'v2/sub/'||t.id::text||'/'||j.id::text||'/' prefix,"
    " (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') profile"
    " FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id JOIN vr2_jobs j ON j.workflow_id=w.id"
    " WHERE t.id=$1::uuid AND w.id=$2::uuid AND t.runtime_owner='rust' AND t.stopped_status IS NULL"
    " AND t.status<>'canceled' AND w.state='running' AND w.current_stage='render'"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
    " AND j.task_id=t.id AND j.generation=w.generation AND j.stage='subtitle' AND j.state='succeeded'"
    " AND NOT (w.configuration ?| ARRAY['after_render_publish','subtitle_resume_plan'])"
    " AND EXISTS(SELECT 1 FROM vr2_jobs render WHERE render.task_id=t.id AND render.workflow_id=w.id"
    " AND render.generation=w.generation AND render.stage='render' AND render.state IN ('pending','running')))"
    " SELECT a.storage_key,a.sha256,a.size_bytes::text,seg.storage_key,seg.sha256,seg.size_bytes::text,"
    " srt.storage_key,srt.sha256,srt.size_bytes::text,ass.storage_key,ass.sha256,ass.size_bytes::text,"
    " COALESCE(c#>'{render,primary_font_scale_percent}',c#>'{subtitle,primary_font_scale_percent}',"
    " profile->'primary_font_scale_percent','100'::jsonb)::text,"
    " COALESCE(c#>'{render,secondary_font_scale_percent}',c#>'{subtitle,secondary_font_scale_percent}',"
    " profile->'secondary_font_scale_percent','100'::jsonb)::text"
    " FROM source s JOIN LATERAL (SELECT storage_key,sha256,size_bytes FROM assets WHERE task_id=s.id"
    " AND kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
    " JOIN assets seg ON seg.task_id=s.id AND seg.kind='segments_json' AND seg.storage_key=s.prefix||'segments.json'"
    " JOIN assets srt ON srt.task_id=s.id AND srt.kind='subtitle_srt' AND srt.storage_key=s.prefix||'subtitle.srt'"
    " LEFT JOIN assets ass ON ass.task_id=s.id AND ass.kind='subtitle_ass' AND ass.storage_key=s.prefix||'subtitle.ass'"
    " AND ass.storage_key=s.r->>'ass_key' WHERE s.r->>'segments_key'=seg.storage_key AND s.r->>'srt_key'=srt.storage_key"
    " AND (s.r->>'ass_key' IS NULL OR ass.storage_key IS NOT NULL) AND s.r->'no_speech' IS DISTINCT FROM 'true'::jsonb"
    " LIMIT 2";

static bool positive(const char *s,uint64_t *n) {
    if (!s || !*s || *s=='0') return false;
    *n=0;
    for (;*s;++s) {
        if (*s<'0'||*s>'9') return false;
        unsigned d=(unsigned)(*s-'0');
        if (*n>(UINT64_MAX-d)/10U) return false;
        *n=*n*10U+d;
    }
    return true;
}

static bool digest_matches(const char *data,size_t n,const char *expected) {
    unsigned char hash[32];
    static const char digits[]="0123456789abcdef";
    if (!vr_crypto_sha256((const unsigned char *)data,n,hash)) return false;
    for (size_t i=0;i<sizeof(hash);++i)
        if (expected[2U*i]!=digits[hash[i]>>4U] || expected[2U*i+1U]!=digits[hash[i]&15U]) return false;
    return true;
}

bool vr_render_snapshot_ass(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool overlay_band,char **script,size_t *bytes,vr_error *error) {
    vr_db_result *row=NULL;
    char *snapshot=NULL;
    size_t length=0;
    int video=-1;
    uint32_t dimensions[2];
    bool okay=false;
    *script=NULL;*bytes=0;
    if (!vr_db_query_params(db,render_input,2,(const char *const[]){task,workflow},&row,error)) return false;
    if (vr_db_result_rows(row)!=1U || vr_db_result_columns(row)!=14U) goto conflict;
    uint64_t primary,secondary;
    if (!positive(vr_db_result_value(row,0,12,NULL),&primary) || primary<25 || primary>300 ||
        !positive(vr_db_result_value(row,0,13,NULL),&secondary) || secondary<25 || secondary>300) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"subtitle font scales must be 25..300");goto done;
    }
    for (size_t i=0;i<12;i+=3) {
        const char *key=vr_db_result_value(row,0,i,NULL),*sha=vr_db_result_value(row,0,i+1,NULL);
        if (i==9 && !key) continue;
        uint64_t size,actual;
        char digest[65];
        if (!key || !sha || strlen(sha)!=64 || !positive(vr_db_result_value(row,0,i+2,NULL),&size)) goto conflict;
        if (i==3) {
            if (size>SNAPSHOT_LIMIT) goto conflict;
            if (!vr_storage_read_file(config->storage_root,key,SNAPSHOT_LIMIT,&snapshot,&length,error)) goto done;
            if (size!=length || !digest_matches(snapshot,length,sha)) goto conflict;
        } else {
            int fd=vr_storage_open_file(config->storage_root,key,&actual,error);
            if (fd<0) goto done;
            bool valid=actual==size && vr_storage_fd_sha256(fd,digest,&actual,error) && actual==size && !strcmp(digest,sha);
            if (!i) video=fd; else close(fd);
            if (!valid) goto conflict;
        }
    }
    if (!vr_probe_video_dimensions(config->ffprobe_binary,video,dimensions,error)) goto done;
    okay=vr_subtitle_snapshot_ass(snapshot,length,vr_db_result_value(row,0,1,NULL),dimensions,
                                  (uint32_t)primary,(uint32_t)secondary,overlay_band,script,bytes,error);
    goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"render input receipt is missing, ambiguous or changed");
done:
    if (video>=0) close(video);
    free(snapshot);vr_db_result_free(row);return okay;
}
