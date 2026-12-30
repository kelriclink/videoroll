#include "videoroll/translation_fit.h"
#include "translation_grounding_internal.h"
#include "videoroll/json.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define FIT_COPY_LIMIT (128U*1024U*1024U)
#define FIT_DOC_LIMIT (2U*1024U*1024U)
#define FIT_ATTEMPTS 512U
static const char reference_prefix[]=VR_TRANSLATION_REFERENCE_PREFIX;
static const char *const kinds[]={"terminology","characters","ambiguities"};
static const char *const fields[]={"source","name","term"};
static const size_t caps[]={64,32,32};
typedef struct {
    uint64_t base,budget;
    size_t bytes,attempts,work,system_bytes,system_chars;
    normalized *cues;
    size_t count;
    vr_error *e;
    bool index;
} fit_state;
typedef struct {yyjson_val *row;size_t index,kind;bool unrelated;} ranked_row;
static bool fail(fit_state *s,vr_error_code code,const char *message){vr_error_set(s->e,code,"%s",message);return false;}
static bool put(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,yyjson_mut_val *v){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key);
    return k&&v&&yyjson_mut_obj_put(obj,k,v);
}
static yyjson_mut_val *ctx(yyjson_mut_doc *d){return yyjson_mut_obj_get(yyjson_mut_doc_get_root(d),"context");}
static yyjson_mut_val *object_at(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key){
    yyjson_mut_val *v=yyjson_mut_obj_get(obj,key);
    if(!yyjson_mut_is_obj(v)){v=yyjson_mut_obj(d);if(!put(d,obj,key,v))return NULL;}
    return v;
}
static bool allowed(fit_state *s,yyjson_mut_doc *trial,bool *fits){
    *fits=false;
    if(++s->attempts>FIT_ATTEMPTS)return fail(s,VR_ERROR_INVALID_ARGUMENT,"translation context fit exceeds bounded trials");
    if(!vr_translation_memory_result_fits(trial,s->e))return false;
    size_t n=0;char *raw=yyjson_mut_write(trial,0,&n);
    if(!raw)return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to serialize translation context");
    if(n>FIT_COPY_LIMIT-s->bytes){free(raw);return fail(s,VR_ERROR_INVALID_ARGUMENT,"translation context fit exceeds aggregate copy budget");}
    s->bytes+=n;
    free(raw);
    yyjson_mut_doc *ref=yyjson_mut_doc_mut_copy(trial,NULL);
    if(!ref)return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation context reference");
    if(!s->index)yyjson_mut_obj_remove_key(yyjson_mut_doc_get_root(ref),"translation_constraints");
    raw=yyjson_mut_write(ref,0,&n);yyjson_mut_doc_free(ref);
    if(!raw)return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to serialize context reference");
    char *canonical=NULL;size_t len=0;
    bool ok=vr_json_canonicalize_serde(raw,n,FIT_DOC_LIMIT,&canonical,&len,s->e);
    free(raw);
    if(!ok){free(canonical);return false;}
    size_t chars=s->system_chars;
    for(size_t i=0;i<len;i++)if(((unsigned char)canonical[i]&0xc0U)!=0x80U)chars++;
    free(canonical);
    size_t bytes=len+s->system_bytes,half=bytes/2U+bytes%2U;
    uint64_t tokens=(uint64_t)(chars>half?chars:half);
    *fits=s->budget==UINT64_MAX||(s->base<=s->budget&&tokens<=s->budget-s->base);
    return true;
}
static bool settle(fit_state *s,yyjson_mut_doc **selected,yyjson_mut_doc *trial,bool *accepted){
    if(!trial)return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation context trial");
    bool ok=allowed(s,trial,accepted);
    if(ok&&*accepted){yyjson_mut_doc_free(*selected);*selected=trial;}
    else yyjson_mut_doc_free(trial);
    return ok;
}
static bool ground(fit_state *s,yyjson_val *v,bool *found){
    *found=false;if(!yyjson_is_str(v))return true;
    vr_ground_pattern p={0};
    if(!vr_ground_pattern_init(yyjson_get_str(v),yyjson_get_len(v),&p,s->e))return false;
    bool ok=true;
    for(size_t i=0;i<s->count&&!*found;i++)if(!vr_ground_match(&s->cues[i],&p,&s->work,found,s->e)){ok=false;break;}
    vr_ground_pattern_clear(&p);return ok;
}
static int rank_compare(const void *av,const void *bv){
    const ranked_row *a=av,*b=bv;
    if(a->unrelated!=b->unrelated)return a->unrelated?1:-1;
    if(a->index!=b->index)return a->index>b->index?-1:1;
    return (a->kind>b->kind)-(a->kind<b->kind);
}
static bool add_record(fit_state *s,yyjson_mut_doc **selected,const ranked_row *row){
    yyjson_mut_doc *trial=yyjson_mut_doc_mut_copy(*selected,NULL);
    yyjson_mut_val *m=trial?object_at(trial,ctx(trial),"memory"):NULL;
    yyjson_mut_val *a=yyjson_mut_obj_get(m,kinds[row->kind]);
    if(m&&!yyjson_mut_is_arr(a)){a=yyjson_mut_arr(trial);if(!put(trial,m,kinds[row->kind],a))a=NULL;}
    yyjson_mut_val *v=trial?yyjson_val_mut_copy(trial,row->row):NULL;
    if(!a||!v||!yyjson_mut_arr_append(a,v)){yyjson_mut_doc_free(trial);return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to append translation context record");}
    bool accepted=false;return settle(s,selected,trial,&accepted);
}
static bool set_path(yyjson_mut_doc *d,const char *const *path,size_t depth,yyjson_mut_val *v){
    yyjson_mut_val *o=ctx(d);
    for(size_t i=0;i+1U<depth&&o;i++)o=object_at(d,o,path[i]);
    return o&&put(d,o,path[depth-1U],v);
}
static bool add_text(fit_state *s,yyjson_mut_doc **selected,const char *const *path,size_t depth,yyjson_val *v){
    if(!yyjson_is_str(v))return true;
    const char *text=yyjson_get_str(v);size_t len=yyjson_get_len(v),count=0;
    if(!len)return true;
    size_t *ends=malloc((len+1U)*sizeof(*ends));
    if(!ends)return fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to index context text");
    ends[0]=0;for(size_t i=1;i<=len;i++)if(i==len||((unsigned char)text[i]&0xc0U)!=0x80U)ends[++count]=i;
    size_t low=0,high=count;bool ok=true;
    while(low<high){
        size_t n=low+(high-low+1U)/2U;yyjson_mut_doc *trial=yyjson_mut_doc_mut_copy(*selected,NULL);
        if(!trial||!set_path(trial,path,depth,yyjson_mut_strncpy(trial,text,ends[n]))){yyjson_mut_doc_free(trial);ok=fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to copy context text");break;}
        bool fits=false;ok=allowed(s,trial,&fits);yyjson_mut_doc_free(trial);
        if(!ok)break;
        if(fits)low=n;else high=n-1U;
    }
    if(ok&&low&&!set_path(*selected,path,depth,yyjson_mut_strncpy(*selected,text,ends[low])))ok=fail(s,VR_ERROR_OUT_OF_MEMORY,"unable to add context text");
    free(ends);return ok;
}
static bool fit_context(const char *raw,size_t length,const vr_translation_rows *batch,
                        fit_state s,yyjson_mut_doc **out){
    *out=NULL;vr_error *e=s.e;bool ok=false,fits=false;
    yyjson_doc *input=vr_translation_memory_document(raw,length,e);
    yyjson_mut_doc *selected=input?yyjson_doc_mut_copy(input,NULL):NULL;
    if(!input)goto done;
    if(!selected)goto oom;
    yyjson_mut_val *c=ctx(selected);
    if(!yyjson_mut_is_obj(c)){ok=true;goto done;}
    yyjson_val *original=yyjson_obj_get(yyjson_doc_get_root(input),"context"),*memory=yyjson_obj_get(original,"memory");
    yyjson_mut_val *m=yyjson_mut_obj_get(c,"memory");
    for(size_t k=0;k<3;k++){
        yyjson_mut_val *a=yyjson_mut_obj_get(m,kinds[k]);size_t n=yyjson_mut_arr_size(a);
        if(n>caps[k]&&!yyjson_mut_arr_remove_range(a,caps[k],n-caps[k]))goto oom;
    }
    if(!allowed(&s,selected,&fits))goto done;
    if(fits){ok=true;goto done;}
    yyjson_mut_obj_remove_key(c,"memory");yyjson_mut_obj_remove_key(c,"running_summary");
    if(!allowed(&s,selected,&fits))goto done;
    if(!fits){ok=true;goto done;}
    if(!batch||batch->count>1024U||(batch->count&&!batch->rows)){fail(&s,VR_ERROR_INVALID_ARGUMENT,"invalid translation fit cue batch");goto done;}
    ranked_row ranked[128];size_t nr=0;
    if(yyjson_is_obj(memory)){
        s.cues=calloc(batch->count?batch->count:1U,sizeof(*s.cues));s.count=batch->count;
        if(!s.cues)goto oom;
        size_t total=0;
        for(size_t i=0;i<s.count;i++){
            const vr_translation_row *r=&batch->rows[i];
            if((!r->text&&r->length)||r->length>16U*1024U*1024U-total){fail(&s,VR_ERROR_INVALID_ARGUMENT,"translation fit cue bytes exceed budget");goto done;}
            total+=r->length;
            if(!vr_quality_normalize(r->text?r->text:"",r->length,true,&s.cues[i],e))goto done;
        }
        for(size_t k=0;k<3;k++){
            yyjson_val *a=yyjson_obj_get(memory,kinds[k]),*row;size_t i,n;
            yyjson_arr_foreach(a,i,n,row){
                if(i>=caps[k])break;
                bool found=false;
                if(!ground(&s,yyjson_obj_get(row,fields[k]),&found))goto done;
                yyjson_val *alias;size_t ai,an;
                yyjson_arr_foreach(yyjson_obj_get(row,"aliases"),ai,an,alias){
                    if(found)break;
                    if(!ground(&s,alias,&found))goto done;
                }
                ranked[nr++]=(ranked_row){.row=row,.index=i,.kind=k,.unrelated=!found};
            }
        }
        qsort(ranked,nr,sizeof(*ranked),rank_compare);
        yyjson_mut_doc *trial=yyjson_mut_doc_mut_copy(selected,NULL);
        yyjson_mut_val *mem=trial?yyjson_mut_obj(trial):NULL;
        yyjson_val *version=yyjson_obj_get(memory,"version");
        if(!mem||!put(trial,mem,"version",version?yyjson_val_mut_copy(trial,version):yyjson_mut_null(trial))){yyjson_mut_doc_free(trial);goto oom;}
        for(size_t k=0;k<3;k++)if(!put(trial,mem,kinds[k],yyjson_mut_arr(trial))){yyjson_mut_doc_free(trial);goto oom;}
        if(!put(trial,ctx(trial),"memory",mem)){yyjson_mut_doc_free(trial);goto oom;}
        if(!settle(&s,&selected,trial,&fits))goto done;
    }
    for(size_t i=0;i<nr&&!ranked[i].unrelated;i++)if(!add_record(&s,&selected,&ranked[i]))goto done;
    if(!add_text(&s,&selected,(const char *const[]){"running_summary"},1U,yyjson_obj_get(original,"running_summary")))goto done;
    if(yyjson_is_obj(memory)){
        yyjson_val *scene=yyjson_obj_get(memory,"recent_scene");
        if(yyjson_is_obj(scene)){
            yyjson_mut_doc *trial=yyjson_mut_doc_mut_copy(selected,NULL);
            if(!trial||!set_path(trial,(const char *const[]){"memory","recent_scene"},2U,yyjson_val_mut_copy(trial,scene))){yyjson_mut_doc_free(trial);goto oom;}
            if(!settle(&s,&selected,trial,&fits))goto done;
            yyjson_val *summary=yyjson_obj_get(scene,"summary");
            if(!fits&&yyjson_is_str(summary)){
                trial=yyjson_mut_doc_mut_copy(selected,NULL);
                yyjson_mut_val *obj=trial?yyjson_mut_obj(trial):NULL;yyjson_val *id=yyjson_obj_get(scene,"scene_id");
                if(!obj||!put(trial,obj,"scene_id",id?yyjson_val_mut_copy(trial,id):yyjson_mut_null(trial))||
                   !set_path(trial,(const char *const[]){"memory","recent_scene"},2U,obj)){yyjson_mut_doc_free(trial);goto oom;}
                if(!settle(&s,&selected,trial,&fits))goto done;
                if(fits&&!add_text(&s,&selected,(const char *const[]){"memory","recent_scene","summary"},3U,summary))goto done;
            }
        }
        if(!add_text(&s,&selected,(const char *const[]){"memory","topic"},2U,yyjson_obj_get(memory,"topic"))||
           !add_text(&s,&selected,(const char *const[]){"memory","style_notes"},2U,yyjson_obj_get(memory,"style_notes")))goto done;
    }
    for(size_t i=0;i<nr;i++)if(ranked[i].unrelated&&!add_record(&s,&selected,&ranked[i]))goto done;
    ok=true;goto done;
oom:fail(&s,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation context fit");
done:
    if(s.cues)for(size_t i=0;i<s.count;i++)vr_quality_normalized_clear(&s.cues[i]);
    free(s.cues);yyjson_doc_free(input);
    if(ok)*out=selected;else yyjson_mut_doc_free(selected);
    return ok;
}

bool vr_translation_fit_context(const char *raw,size_t length,const vr_translation_rows *batch,
                                uint64_t base_tokens,uint64_t budget,yyjson_mut_doc **out,vr_error *e){
    return fit_context(raw,length,batch,(fit_state){.base=base_tokens,.budget=budget,.e=e,
        .system_bytes=sizeof(reference_prefix)-1,.system_chars=sizeof(reference_prefix)-1},out);
}

bool vr_translation_fit_index_context(const char *raw,size_t length,const vr_translation_rows *batch,
    size_t system_bytes,size_t system_chars,uint64_t user_tokens,uint64_t budget,
    yyjson_mut_doc **out,vr_error *e){
    return fit_context(raw,length,batch,(fit_state){.base=user_tokens,.budget=budget,.e=e,
        .system_bytes=system_bytes,.system_chars=system_chars,.index=true},out);
}
