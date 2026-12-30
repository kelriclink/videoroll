#define _POSIX_C_SOURCE 200809L
#include "subtitle_asr_worker.h"
#include "videoroll/json.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool identity(const vr_external_subtitle_profile *p,char hash[65],vr_error *e){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    char *raw=NULL,*canonical=NULL;size_t n=0,m=0;
    if(o&&yyjson_mut_obj_add_uint(d,o,"version",1)&&yyjson_mut_obj_add_str(d,o,"source_url",p->source_url)&&
       yyjson_mut_obj_add_str(d,o,"video_sha256",p->raw.digest)&&yyjson_mut_obj_add_str(d,o,"mode",p->youtube_mode)&&
       yyjson_mut_obj_add_str(d,o,"target",p->target)){
        yyjson_mut_doc_set_root(d,o);raw=yyjson_mut_write(d,0,&n);
    }
    bool ok=raw&&vr_json_canonicalize_serde(raw,n,65536,&canonical,&m,e)&&vr_subtitle_hash(canonical,m,hash);
    free(raw);free(canonical);yyjson_mut_doc_free(d);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"caption identity encoding failed");
    return ok;
}

static const char *field(yyjson_val *value,const char *key){
    yyjson_val *v=yyjson_obj_get(value,key);
    const char *str=yyjson_get_str(v);
    return str&&strlen(str)==yyjson_get_len(v)?str:"";
}

typedef struct { size_t index; uint64_t start; } caption_order;

static int by_start(const void *left,const void *right){
    const caption_order *a=left,*b=right;
    if(a->start!=b->start)return a->start<b->start?-1:1;
    return (a->index>b->index)-(a->index<b->index);
}

static bool normalize_order(vr_asr_overlap_cue **rows,size_t *count){
    size_t n=*count;
    if(n<2)return true;
    caption_order *index=malloc(n*sizeof(*index));
    vr_asr_overlap_cue *sorted=malloc(n*sizeof(*sorted));
    if(!index||!sorted){free(index);free(sorted);return false;}
    for(size_t i=0;i<n;i++)index[i]=(caption_order){i,(*rows)[i].start_ms};
    qsort(index,n,sizeof(*index),by_start);
    size_t used=0;
    for(size_t i=0;i<n;i++){
        vr_asr_overlap_cue next=(*rows)[index[i].index];
        const vr_asr_overlap_cue *prior=used?&sorted[used-1]:NULL;
        /* The SRT parser emits text and timing only. Keep the first of
         * adjacent equivalent cues after the stable time sort. */
        if(prior&&prior->start_ms==next.start_ms&&prior->end_ms==next.end_ms&&!strcmp(prior->text,next.text)){
            free(next.text);free(next.secondary_text);
        }else sorted[used++]=next;
    }
    free(index);free(*rows);*rows=sorted;*count=used;return true;
}

static bool accept(vr_external_subtitle_profile *p,yyjson_val *selection,yyjson_val *array,uint64_t end,
    bool fresh,vr_asr_overlap_cue **rows,size_t *count,char **language){
    const char *lang=field(selection,"language"),*type=field(selection,"source");
    vr_asr_overlap_cue *cues=NULL;size_t n=0,used=0;
    if(!*lang||strlen(lang)>64||strcmp(field(selection,"reason"),p->youtube_mode)||
       (strcmp(type,"subtitles")&&strcmp(type,"automatic_captions"))||
       !vr_subtitle_read_cues(array,UINT64_MAX,&cues,&n))return false;
    if(fresh&&!normalize_order(&cues,&n)){vr_asr_overlap_typed_free(cues,n);return false;}
    for(size_t i=0;i<n;i++){
        if(cues[i].start_ms>=end||!cues[i].text[strspn(cues[i].text," \t\r\n")]){
            free(cues[i].text);free(cues[i].secondary_text);continue;
        }
        if(cues[i].end_ms>end)cues[i].end_ms=end;
        cues[used++]=cues[i];
    }
    if(!used)goto bad;
    for(size_t i=1;i<used;i++)if(cues[i].start_ms<cues[i-1].start_ms)goto bad;
    size_t bytes=0;char *raw=yyjson_val_write(selection,0,&bytes);
    yyjson_doc *copy=raw?yyjson_read(raw,bytes,0):NULL;free(raw);
    if(!copy||!(*language=strdup(lang))){yyjson_doc_free(copy);goto bad;}
    p->selection=copy;*rows=cues;*count=used;
    if(!strcmp(p->youtube_mode,"target")){p->translate=false;p->bilingual=false;}
    return true;
bad:
    vr_asr_overlap_typed_free(cues,used);return false;
}

bool vr_subtitle_preferred_captions(vr_subtitle_execution *s,double duration,vr_asr_overlap_cue **rows,
    size_t *count,char **language,vr_error *e){
    *rows=NULL;*count=0;*language=NULL;
    vr_external_subtitle_profile *p=&s->profile;
    if(!p->source_url||!*p->source_url||!isfinite(duration)||duration<=0||duration>48*3600)return true;
    uint64_t end=(uint64_t)(duration*1000);
    char key[160],hash[65],*raw=NULL,*selection=NULL,*cues=NULL;size_t n=0;
    if(!vr_subtitle_check(s,true,e)||!identity(p,hash,e))return false;
    snprintf(key,sizeof(key),"v2/sub/%s/%s/work/youtube-captions.json",s->lease.task_id,s->lease.job_id);
    vr_error ignored={0};
    if(vr_storage_read_file(s->config->storage_root,key,VR_SUBTITLE_CHECKPOINT_LIMIT,&raw,&n,&ignored)){
        yyjson_doc *d=yyjson_read(raw,n,0);
        yyjson_val *obj=yyjson_doc_get_root(d),*cap=yyjson_obj_get(obj,"captions");
        bool hit=!strcmp(field(obj,"fingerprint"),hash)&&accept(p,yyjson_obj_get(cap,"selection"),
            yyjson_obj_get(cap,"cues"),end,false,rows,count,language);
        yyjson_doc_free(d);free(raw);raw=NULL;
        if(hit)return true;
    }
    vr_error_clear(&ignored);
    bool fetched=vr_youtube_caption_fetch(s->db,s->config,p->source_url,p->target,p->youtube_mode,
        vr_subtitle_guard,s,&selection,&cues,&ignored);
    bool ok=!s->stale&&!s->paused&&!s->db_failed;
    if(!ok)*e=ignored;
    else ok=vr_subtitle_check(s,true,e);
    if(ok&&fetched){
        yyjson_doc *chosen=yyjson_read(selection,strlen(selection),0),*lines=yyjson_read(cues,strlen(cues),0);
        if(accept(p,yyjson_doc_get_root(chosen),yyjson_doc_get_root(lines),end,true,rows,count,language)){
            yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
            yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL,*cap=o?yyjson_mut_obj_add_obj(d,o,"captions"):NULL;
            if(cap&&yyjson_mut_obj_add_str(d,o,"fingerprint",hash)&&
               yyjson_mut_obj_add_val(d,cap,"selection",yyjson_val_mut_copy(d,yyjson_doc_get_root(chosen)))&&
               yyjson_mut_obj_add_val(d,cap,"cues",vr_subtitle_cues_json(d,*rows,*count,false))){
                yyjson_mut_doc_set_root(d,o);raw=yyjson_mut_write(d,0,&n);
            }
            ok=raw&&n<=VR_SUBTITLE_CHECKPOINT_LIMIT&&vr_subtitle_save_checkpoint(s,key,raw,n,e);
            if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"caption checkpoint encoding failed");
            free(raw);yyjson_mut_doc_free(d);
        }
        yyjson_doc_free(chosen);yyjson_doc_free(lines);
    }
    free(selection);free(cues);return ok;
}
