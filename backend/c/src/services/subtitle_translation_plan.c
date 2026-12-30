#include "subtitle_translation_plan.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

static double gap(const vr_asr_overlap_cue *a,const vr_asr_overlap_cue *b){
    return b->start_ms>a->end_ms?(double)(b->start_ms-a->end_ms)/1000.0:0.0;
}
static int compare_double(const void *a,const void *b){
    double x=*(const double *)a,y=*(const double *)b;
    return (x>y)-(x<y);
}
static double percentile(const double *gaps,size_t n,double p){
    double x=p*(double)(n-1),f=x-floor(x);
    size_t lo=(size_t)x,hi=lo+1<n?lo+1:lo;
    return gaps[lo]*(1-f)+gaps[hi]*f;
}
/* Rust trims whitespace first, then any number of these closing characters. */
static int punctuation(const char *text){
    const uint8_t *s=(const uint8_t *)text;
    size_t n=strlen(text);
    if(n>INT32_MAX)return 0;
    int32_t i=(int32_t)n;
    UChar32 c=0;
    do{if(!i)return 0;U8_PREV(s,0,i,c);}while(u_isUWhiteSpace(c));
    while(c=='"'||c=='\''||c==0x201d||c==0x2019||c==0xff09||c==')'||c==']'){
        if(!i)return 0;
        U8_PREV(s,0,i,c);
    }
    switch(c){
    case '.':case '!':case '?':case 0x3002:case 0xff01:case 0xff1f:return 65;
    case ',':case 0xff0c:case 0x3001:case ';':case 0xff1b:case ':':case 0xff1a:return 28;
    default:return 0;
    }
}

bool vr_subtitle_scene_plan_build(const vr_asr_overlap_cue *rows,size_t count,size_t width,
    bool pack,vr_subtitle_scene_plan *plan,vr_error *error){
    *plan=(vr_subtitle_scene_plan){.soft=1.2,.hard=2.5};
    if(!count)return true;
    if(!width||count>SIZE_MAX/sizeof(*plan->scenes)||count>SIZE_MAX/sizeof(double)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle scene plan size");return false;
    }
    double *gaps=malloc(count*sizeof(*gaps));
    plan->scenes=malloc(count*sizeof(*plan->scenes));
    plan->batches=malloc(count*sizeof(*plan->batches));
    if(!gaps||!plan->scenes||!plan->batches){
        free(gaps);vr_subtitle_scene_plan_clear(plan);
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"cannot allocate subtitle scene plan");return false;
    }
    size_t n=0;
    for(size_t i=1;i<count;i++){
        double g=gap(&rows[i-1],&rows[i]);
        if(g>=0.08&&g<=8.0)gaps[n++]=g;
    }
    if(n>=4){
        qsort(gaps,n,sizeof(*gaps),compare_double);
        double soft=fmin(fmax(percentile(gaps,n,0.75),0.7),1.6);
        double hard=fmax(soft+0.75,fmin(fmax(percentile(gaps,n,0.9)*1.35,2.0),4.0));
        plan->soft=round(soft*1000.0)/1000.0;
        plan->hard=round(hard*1000.0)/1000.0;
    }
    free(gaps);
    size_t start=0;
    for(size_t i=1;i<count;i++){
        const vr_asr_overlap_cue *prev=&rows[i-1];
        double g=gap(prev,&rows[i]);
        if(g>=plan->hard||(g>=plan->soft&&i-start>=4&&punctuation(prev->text)==65)||
           i-start>=24||(prev->end_ms>=rows[start].start_ms&&prev->end_ms-rows[start].start_ms>=90000)){
            plan->scenes[plan->scene_count++]=(vr_subtitle_span){start,i};start=i;
        }
    }
    plan->scenes[plan->scene_count++]=(vr_subtitle_span){start,count};
    for(size_t j=0;j<plan->scene_count;j++){
        vr_subtitle_span scene=plan->scenes[j];
        for(start=scene.start;start<scene.end;){
            size_t hard=scene.end-start>width?start+width:scene.end,chosen=hard;
            if(hard!=scene.end&&hard-start>1){
                /* 0.6 * length can never land exactly on a half integer. */
                size_t first=start+(size_t)round((double)(hard-start)*0.6);
                double best=0;
                for(size_t i=first;i<=hard;i++){
                    double g=gap(&rows[i-1],&rows[i]);
                    double score=(double)punctuation(rows[i-1].text)+
                        (g>=2.5?100.0:g>=1.2?70.0:g>=0.6?35.0:0.0)+(double)(i-start)*0.75;
                    if(score>=best){best=score;chosen=i;}
                }
                if(best<45.0)chosen=hard;
            }
            if(pack&&plan->batch_count&&chosen-plan->batches[plan->batch_count-1].start<=width)
                plan->batches[plan->batch_count-1].end=chosen;
            else plan->batches[plan->batch_count++]=(vr_subtitle_span){start,chosen};
            start=chosen;
        }
    }
    return true;
}

void vr_subtitle_scene_plan_clear(vr_subtitle_scene_plan *plan){
    free(plan->scenes);free(plan->batches);*plan=(vr_subtitle_scene_plan){0};
}

static bool put_gaps(yyjson_mut_doc *doc,yyjson_mut_val *obj,const vr_subtitle_scene_plan *plan){
    return yyjson_mut_obj_add_real(doc,obj,"soft_gap_seconds",plan->soft)&&
        yyjson_mut_obj_add_real(doc,obj,"hard_gap_seconds",plan->hard);
}
static bool add_source(yyjson_mut_doc *doc,yyjson_mut_val *array,size_t index,const char *text,
    const char *translation,bool previous){
    /* First 240 Unicode scalars after collapsing whitespace. */
    char cleaned[4*240+1];
    size_t bytes=0,chars=0,len=strlen(text);
    if(len>INT32_MAX)return false;
    bool space=false;
    for(int32_t i=0;i<(int32_t)len&&chars<240;){
        int32_t first=i;UChar32 cp;
        U8_NEXT((const uint8_t *)text,i,(int32_t)len,cp);
        if(cp<0)return false;
        if(u_isUWhiteSpace(cp)){space=chars!=0;continue;}
        if(space){cleaned[bytes++]=' ';space=false;if(++chars==240)break;}
        size_t n=(size_t)(i-first);
        memcpy(cleaned+bytes,text+first,n);bytes+=n;chars++;
    }
    yyjson_mut_val *row=yyjson_mut_obj(doc);
    if(!row||!yyjson_mut_arr_append(array,row)||!yyjson_mut_obj_add_uint(doc,row,"idx",index+1)||
       !yyjson_mut_obj_add_strncpy(doc,row,"text",cleaned,bytes))return false;
    if(!previous)return true;
    if(!translation)return yyjson_mut_obj_add_null(doc,row,"translation");
    bytes=strlen(translation);
    int32_t end=0;
    if(bytes>INT32_MAX)return false;
    U8_FWD_N((const uint8_t *)translation,end,(int32_t)bytes,240);
    return yyjson_mut_obj_add_strncpy(doc,row,"translation",translation,(size_t)end);
}

yyjson_mut_val *vr_subtitle_scene_context(yyjson_mut_doc *d,const vr_subtitle_scene_plan *plan,
    const vr_asr_overlap_cue *source,const vr_asr_overlap_cue *translated,size_t count,size_t batch,size_t scene){
    vr_subtitle_span b=plan->batches[batch],s=plan->scenes[scene];
    yyjson_mut_val *out=yyjson_mut_obj(d),*before,*after,*bounds,*gaps,*info;
    if(!out||!(before=yyjson_mut_obj_add_arr(d,out,"previous_source"))||
       !(after=yyjson_mut_obj_add_arr(d,out,"next_source"))||!(bounds=yyjson_mut_obj_add_obj(d,out,"batch"))||
       !(gaps=yyjson_mut_obj_add_obj(d,out,"adaptive_scene_profile"))||!(info=yyjson_mut_obj_add_obj(d,out,"scene"))||
       !yyjson_mut_obj_add_uint(d,bounds,"segment_start",b.start+1)||!yyjson_mut_obj_add_uint(d,bounds,"segment_end",b.end)||
       !put_gaps(d,gaps,plan)||!yyjson_mut_obj_add_uint(d,info,"scene_id",scene+1)||
       !yyjson_mut_obj_add_uint(d,info,"segment_start",s.start+1)||!yyjson_mut_obj_add_uint(d,info,"segment_end",s.end)||
       !yyjson_mut_obj_add_real(d,info,"time_start",(double)source[s.start].start_ms/1000.0)||
       !yyjson_mut_obj_add_real(d,info,"time_end",(double)source[s.end-1].end_ms/1000.0)||
       !yyjson_mut_obj_add_uint(d,info,"batch_offset",b.start-s.start)||
       !yyjson_mut_obj_add_uint(d,info,"batch_count",b.end-b.start))return NULL;
    if(b.end>s.end){
        yyjson_mut_val *boundaries=yyjson_mut_obj_add_arr(d,out,"scene_boundaries");
        if(!boundaries)return NULL;
        for(size_t i=scene;i<plan->scene_count&&plan->scenes[i].start<b.end;i++){
            vr_subtitle_span boundary=plan->scenes[i];
            yyjson_mut_val *row=yyjson_mut_arr_add_obj(d,boundaries);
            if(!row||!yyjson_mut_obj_add_uint(d,row,"scene_id",i+1)||
               !yyjson_mut_obj_add_uint(d,row,"segment_start",boundary.start+1)||
               !yyjson_mut_obj_add_uint(d,row,"segment_end",boundary.end)||
               !yyjson_mut_obj_add_uint(d,row,"batch_start",(b.start>boundary.start?b.start:boundary.start)+1)||
               !yyjson_mut_obj_add_uint(d,row,"batch_end",b.end<boundary.end?b.end:boundary.end))return NULL;
        }
    }
    for(size_t i=b.start>3?b.start-3:0;i<b.start;i++)
        if(!add_source(d,before,i,source[i].text,translated[i].text,true))return NULL;
    for(size_t i=b.end;i<count&&i-b.end<2;i++)
        if(!add_source(d,after,i,source[i].text,NULL,false))return NULL;
    return out;
}

static bool add_ranges(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,const vr_subtitle_span *spans,size_t n){
    yyjson_mut_val *a=yyjson_mut_obj_add_arr(d,o,key);
    if(!a)return false;
    for(size_t i=0;i<n;i++){
        yyjson_mut_val *v=yyjson_mut_arr(d);
        if(!v||!yyjson_mut_arr_add_uint(d,v,spans[i].start)||!yyjson_mut_arr_add_uint(d,v,spans[i].end)||
           !yyjson_mut_arr_append(a,v))return false;
    }
    return true;
}

yyjson_mut_val *vr_subtitle_scene_json(yyjson_mut_doc *doc,const vr_subtitle_scene_plan *plan,yyjson_val *settings,unsigned parallelism){
    yyjson_mut_val *o=yyjson_mut_obj(doc);
    if(!o||!put_gaps(doc,o,plan)||!add_ranges(doc,o,"scenes",plan->scenes,plan->scene_count)||
       !add_ranges(doc,o,"batches",plan->batches,plan->batch_count)||!yyjson_mut_obj_add_uint(doc,o,"parallelism",parallelism))return NULL;
    const char *flags[]={"auto_shrink","auto_recover","merge_short_scenes","share_memory","resume_checkpoints"};
    for(size_t i=0;i<sizeof(flags)/sizeof(*flags);i++){
        char key[48];snprintf(key,sizeof(key),"default_%s",flags[i]);
        if(!yyjson_mut_obj_add_bool(doc,o,flags[i],!yyjson_is_false(yyjson_obj_get(settings,key))))return NULL;
    }
    return o;
}
