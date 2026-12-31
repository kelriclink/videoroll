#define _POSIX_C_SOURCE 200809L
#include "subtitle_external_output.h"
#include "subtitle_language.h"
#include "videoroll/json.h"
#include "videoroll/subtitle_ass_layout.h"
#include "videoroll/subtitle_readability.h"
#include "videoroll/subtitle_srt_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool encode(yyjson_mut_doc *doc,yyjson_mut_val *v,vr_subtitle_file *f,vr_error *error){
    if(!v)return false;
    yyjson_mut_doc_set_root(doc,v);
    size_t n=0;
    char *bytes=yyjson_mut_write(doc,0,&n);
    bool ok=bytes&&vr_json_canonicalize_serde(bytes,n,VR_SUBTITLE_CHECKPOINT_LIMIT,&f->data,&f->length,error)&&
        vr_subtitle_hash(f->data,f->length,f->digest);
    free(bytes);return ok;
}

static bool add(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,yyjson_val *v){
    return v&&yyjson_mut_obj_add_val(d,o,k,yyjson_val_mut_copy(d,v));
}

static bool report(yyjson_mut_doc *d,yyjson_mut_val *o,yyjson_val *result,const vr_external_subtitle_profile *p){
    return add(d,o,"readability",yyjson_obj_get(result,"stats"))&&
        add(d,o,"subtitle_quality",yyjson_obj_get(result,"quality"))&&
        (p->selection?add(d,o,"youtube_subtitle",yyjson_doc_get_root(p->selection)):yyjson_mut_obj_add_null(d,o,"youtube_subtitle"))&&yyjson_mut_obj_add_null(d,o,"subtitle_resume_plan");
}

bool vr_subtitle_output_prepare(const vr_external_subtitle_profile *p,const vr_native_subtitle_lease *lease,
    const vr_video_probe *probe,const vr_asr_overlap_cue *rows,const vr_asr_overlap_cue *translated,size_t count,const char *language,
    yyjson_val *translation,vr_subtitle_output *out,vr_error *error){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_doc *source=NULL,*readable=NULL,*final=NULL;
    char *timeline=NULL;
    bool ok=false;
    const char *task=lease->task_id,*job=lease->job_id;
    out->count=count;
    const char *source_language=language&&*language?language:p->provider.language;
    out->language=vr_subtitle_language_for(translated?p->target:source_language).db;
    out->legacy.kind="segments_json";
    if(!d||!encode(d,vr_subtitle_cues_json(d,rows,count,true),&out->legacy,error))goto done;
    snprintf(out->legacy.key,sizeof(out->legacy.key),"sub/%s/segments_%.16s_%.8s%.4s.json",task,out->legacy.digest,job,job+9);
    if(!count){
        out->receipt=strdup(probe->has_audio?"{\"no_speech\":true,\"reason\":\"no_credible_segments\"}":
            "{\"no_speech\":true,\"reason\":\"no_audio_stream\"}");
        ok=out->receipt!=NULL;goto done;
    }
    if(translated){
        out->final.kind="segments_json";
        if(!encode(d,vr_subtitle_cues_json(d,translated,count,true),&out->final,error))goto done;
    }else out->final=out->legacy;
    snprintf(out->final.key,sizeof(out->final.key),"sub/%s/subtitle_segments_%.16s_%.8s%.4s.json",task,out->final.digest,job,job+9);
    out->metadata.kind="segments_json";out->srt.kind="subtitle_srt";out->ass.kind="subtitle_ass";
    snprintf(out->metadata.key,sizeof(out->metadata.key),"v2/sub/%s/%s/segments.json",task,job);
    snprintf(out->srt.key,sizeof(out->srt.key),"v2/sub/%s/%s/subtitle.srt",task,job);
    snprintf(out->ass.key,sizeof(out->ass.key),"v2/sub/%s/%s/subtitle.ass",task,job);
    yyjson_mut_val *array=vr_subtitle_cues_json(d,rows,count,false);
    if(!array)goto done;
    yyjson_mut_doc_set_root(d,array);
    size_t n=0;
    timeline=yyjson_mut_write(d,0,&n);
    if(!timeline||n>VR_SUBTITLE_CHECKPOINT_LIMIT||!(source=yyjson_read(timeline,n,0)))goto done;
    yyjson_val *cues=yyjson_doc_get_root(source);
    if(translated){
        yyjson_mut_val *output=vr_subtitle_cues_json(d,translated,count,false);
        if(!output||!(final=yyjson_mut_val_imut_copy(output,NULL)))goto done;
    }
    yyjson_val *shown=final?yyjson_doc_get_root(final):cues;
    if(!vr_subtitle_readability_display(cues,shown,yyjson_obj_get(translation,"context_memory"),p->target,p->bilingual,&readable,error))goto done;
    yyjson_val *result=yyjson_doc_get_root(readable),*display=yyjson_obj_get(result,"display");
    yyjson_mut_val *meta=yyjson_mut_obj(d);
    const char *model=p->provider.model;
    if(p->selection&&p->config)model=p->config->asr_model?p->config->asr_model:"whisper-large-v3-turbo";
    if(!meta||!add(d,meta,"source",cues)||!add(d,meta,"translated",shown)||!add(d,meta,"render_display",display)||
       !yyjson_mut_obj_add_bool(d,meta,"render_bilingual",p->bilingual)||!yyjson_mut_obj_add_bool(d,meta,"export_ass",p->export_ass)||
       !report(d,meta,result,p)||!yyjson_mut_obj_add_strcpy(d,meta,"model",model)||
       !yyjson_mut_obj_add_bool(d,meta,"translation",translated!=NULL)||!yyjson_mut_obj_add_strcpy(d,meta,"source_video_sha256",p->raw.digest)||
       !(language?yyjson_mut_obj_add_strcpy(d,meta,"source_language",language):yyjson_mut_obj_add_null(d,meta,"source_language"))||
       !yyjson_mut_obj_add_strcpy(d,meta,"target_language",p->target))goto done;
    if(translation){
        const char *const fields[]={"translation_scenes","translation_quality_issues","context_memory","running_summary","rag_digest","rag_evidence_ids"};
        for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++)
            if(!add(d,meta,fields[i],yyjson_obj_get(translation,fields[i])))goto done;
    }else if(!yyjson_mut_obj_add_arr(d,meta,"rag_evidence_ids")||!yyjson_mut_obj_add_str(d,meta,"rag_digest","")||
        !yyjson_mut_obj_add_null(d,meta,"translation_scenes")||!yyjson_mut_obj_add_arr(d,meta,"translation_quality_issues")||
        !yyjson_mut_obj_add_null(d,meta,"context_memory")||!yyjson_mut_obj_add_str(d,meta,"running_summary",""))goto done;
    if(!encode(d,meta,&out->metadata,error))goto done;
    if(!vr_subtitle_write_srt(display,&out->srt.data,&out->srt.length,error)||
       !vr_subtitle_hash(out->srt.data,out->srt.length,out->srt.digest))goto done;
    if(p->export_ass&&(!vr_subtitle_snapshot_ass(out->metadata.data,out->metadata.length,p->raw.digest,
        (const uint32_t[]){probe->width,probe->height},p->scales[0],p->scales[1],false,&out->ass.data,&out->ass.length,error)||
        !vr_subtitle_hash(out->ass.data,out->ass.length,out->ass.digest)))goto done;
    yyjson_mut_val *receipt=yyjson_mut_obj(d);
    if(!receipt||!report(d,receipt,result,p)||!yyjson_mut_obj_add_bool(d,receipt,"no_speech",false)||
       !yyjson_mut_obj_add_uint(d,receipt,"cues",yyjson_arr_size(display))||!yyjson_mut_obj_add_uint(d,receipt,"aligned_cues",count)||
       !yyjson_mut_obj_add_strcpy(d,receipt,"srt_key",out->srt.key)||!yyjson_mut_obj_add_strcpy(d,receipt,"segments_key",out->metadata.key)||
       !(p->export_ass?yyjson_mut_obj_add_strcpy(d,receipt,"ass_key",out->ass.key):yyjson_mut_obj_add_null(d,receipt,"ass_key")))goto done;
    yyjson_mut_doc_set_root(d,receipt);
    out->receipt=yyjson_mut_write(d,0,NULL);
    ok=out->receipt!=NULL;
done:
    free(timeline);yyjson_doc_free(source);yyjson_doc_free(final);yyjson_doc_free(readable);yyjson_mut_doc_free(d);
    if(!ok&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_INTERNAL,"cannot encode native subtitle artifacts");
    return ok;
}

void vr_subtitle_output_free(vr_subtitle_output *out){
    if(out->final.data!=out->legacy.data)free(out->final.data);
    free(out->legacy.data);free(out->metadata.data);free(out->srt.data);free(out->ass.data);free(out->receipt);
}
