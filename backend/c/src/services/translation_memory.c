#include "videoroll/translation_memory.h"
#include "translation_grounding_internal.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

/* Whole-video overviews can ground terminology in cues outside the chunk. */
#define ROW_LIMIT 100000U
#define MAX_FIELD_CHARS 1500U
#define MAX_FIELD_BYTES (MAX_FIELD_CHARS*4U)
typedef struct {char text[MAX_FIELD_BYTES+1U];size_t len;} field_text;
typedef struct {yyjson_mut_val *value;normalized name;} memory_row;
typedef struct {normalized *cues;size_t count,work;} grounding;
static bool fail(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
static bool clean_take(const char *s,size_t n,size_t limit,field_text *out){
    out->len=0;out->text[0]=0;
    if(!s||n>INT32_MAX||limit>MAX_FIELD_CHARS)return false;
    int32_t i=0;size_t count=0;bool space=false;
    while(i<(int32_t)n&&count<limit){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return false;
        if(u_isUWhiteSpace(cp)){if(count)space=true;continue;}
        if(space){out->text[out->len++]=' ';count++;space=false;}
        if(count==limit)break;
        size_t len=(size_t)(i-start);memcpy(out->text+out->len,s+start,len);out->len+=len;count++;
    }
    out->text[out->len]=0;return true;
}
static bool field(yyjson_val *obj,const char *name,size_t limit,field_text *out){
    yyjson_val *v=yyjson_obj_get(obj,name);
    const char *s=yyjson_get_str(v);return clean_take(s?s:"",s?yyjson_get_len(v):0,limit,out);
}
static bool put(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,yyjson_mut_val *value){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key);return k&&value&&yyjson_mut_obj_put(obj,k,value);
}
static bool put_field(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,const field_text *v){
    return put(d,obj,key,yyjson_mut_strncpy(d,v->text,v->len));
}
static bool same(const normalized *a,const normalized *b){return a->length==b->length&&!memcmp(a->text,b->text,a->length);}
static bool norm_field(yyjson_val *row,const char *key,normalized *out,vr_error *e){
    yyjson_val *v=yyjson_obj_get(row,key);const char *s=yyjson_get_str(v);
    return vr_quality_normalize(s?s:"",s?yyjson_get_len(v):0,true,out,e);
}
static bool grounded(grounding *g,const field_text *name,bool *found,vr_error *e){
    *found=false;
    vr_ground_pattern p={0};
    if(!vr_ground_pattern_init(name->text,name->len,&p,e))return false;
    bool ok=true;
    for(size_t i=0;i<g->count;i++){
        if(!vr_ground_match(&g->cues[i],&p,&g->work,found,e)){ok=false;break;}
        if(*found)break;
    }
    vr_ground_pattern_clear(&p);return ok;
}
static void clear_grounding(grounding *g){
    if(g->cues)for(size_t i=0;i<g->count;i++)vr_quality_normalized_clear(&g->cues[i]);
    free(g->cues);memset(g,0,sizeof(*g));
}
static bool prepare_grounding(const vr_translation_rows *batch,grounding *g,vr_error *e){
    memset(g,0,sizeof(*g));
    if(!batch||batch->count>ROW_LIMIT||(batch->count&&!batch->rows))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation memory cue batch");
    g->cues=calloc(batch->count?batch->count:1U,sizeof(*g->cues));g->count=batch->count;
    if(!g->cues)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation grounding cues");
    size_t total=0;
    for(size_t i=0;i<batch->count;i++){
        const vr_translation_row *r=&batch->rows[i];
        if((!r->text&&r->length)||r->length>16U*1024U*1024U-total){
            clear_grounding(g);return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation memory cue batch exceeds budget");
        }
        total+=r->length;
        if(!vr_quality_normalize(r->text?r->text:"",r->length,true,&g->cues[i],e)){
            clear_grounding(g);return false;
        }
    }
    return true;
}
static yyjson_mut_doc *make_base(yyjson_doc *base,vr_error *e){
    yyjson_val *root=yyjson_doc_get_root(base);
    if(yyjson_is_obj(root))return yyjson_doc_mut_copy(base,NULL);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    if(!obj)goto oom;
    yyjson_mut_doc_set_root(d,obj);
    if(!put(d,obj,"version",yyjson_mut_uint(d,1U))||
       !put(d,obj,"topic",yyjson_mut_strcpy(d,""))||
       !put(d,obj,"style_notes",yyjson_mut_strcpy(d,""))||
       !put(d,obj,"characters",yyjson_mut_arr(d))||
       !put(d,obj,"terminology",yyjson_mut_arr(d))||
       !put(d,obj,"ambiguities",yyjson_mut_arr(d)))goto oom;
    return d;
oom:
    yyjson_mut_doc_free(d);fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation memory");return NULL;
}
static bool set_field(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,const field_text *v,bool existing){
    if(existing&&!v->len)return true;
    return put_field(d,obj,key,v);
}
static bool add_update(yyjson_mut_doc *d,memory_row *rows,size_t *count,size_t limit,unsigned kind,
                        yyjson_val *raw,const char *key,grounding *g,vr_error *e){
    field_text name,target,notes,role,aliases[8];size_t aliases_n=0;
    if(!field(raw,key,kind?160U:120U,&name))goto invalid;
    size_t i,n;yyjson_val *a;
    yyjson_arr_foreach(yyjson_obj_get(raw,"aliases"),i,n,a){
        if(!yyjson_is_str(a))continue;
        if(!clean_take(yyjson_get_str(a),yyjson_get_len(a),120U,&aliases[aliases_n]))goto invalid;
        if(aliases[aliases_n].len&&++aliases_n==8U)break;
    }
    if(!name.len)return true;
    bool found=false;
    if(!grounded(g,&name,&found,e))return false;
    if(!found&&kind==0U)for(i=0;i<aliases_n;i++){
        if(!grounded(g,&aliases[i],&found,e))return false;
        if(found)break;
    }
    if(!found)return true;
    if(kind==0U){
        if(!field(raw,"target_name",120U,&target)||!field(raw,"role",240U,&role)||!field(raw,"notes",500U,&notes))goto invalid;
    }else if(kind==1U){
        if(!field(raw,"target",160U,&target)||!field(raw,"meaning",500U,&notes))goto invalid;
        if(!target.len)return true;
    }else{
        if(!field(raw,"resolution",500U,&target))goto invalid;
        if(!target.len)return true;
    }
    normalized id={0};
    if(!vr_quality_normalize(name.text,name.len,true,&id,e))return false;
    yyjson_mut_val *obj=NULL;bool existing=false;
    for(i=0;i<*count;i++)if(same(&rows[i].name,&id)){obj=rows[i].value;existing=true;break;}
    if(!obj){
        if(*count==limit){vr_quality_normalized_clear(&id);return true;}
        obj=yyjson_mut_obj(d);
        if(!obj){vr_quality_normalized_clear(&id);goto oom;}
    }else if(!yyjson_mut_is_obj(obj)){
        vr_quality_normalized_clear(&id);goto invalid;
    }
    bool ok=set_field(d,obj,key,&name,existing);
    if(kind==0U){
        ok=ok&&set_field(d,obj,"target_name",&target,existing)&&set_field(d,obj,"role",&role,existing)&&set_field(d,obj,"notes",&notes,existing);
        if(ok&&(!existing||aliases_n)){
            yyjson_mut_val *array=yyjson_mut_arr(d);ok=array!=NULL;
            for(i=0;ok&&i<aliases_n;i++){
                yyjson_mut_val *v=yyjson_mut_strncpy(d,aliases[i].text,aliases[i].len);
                ok=v&&yyjson_mut_arr_append(array,v);
            }
            if(ok)ok=put(d,obj,"aliases",array);
        }
    }else if(kind==1U)ok=ok&&set_field(d,obj,"target",&target,existing)&&set_field(d,obj,"meaning",&notes,existing);
    else ok=ok&&set_field(d,obj,"resolution",&target,existing);
    if(!ok){vr_quality_normalized_clear(&id);goto oom;}
    if(!existing){
        rows[*count]=(memory_row){.value=obj,.name=id};(*count)++;
    }else vr_quality_normalized_clear(&id);
    return true;
invalid:
    return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation memory row");
oom:
    return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to merge translation memory row");
}
static bool nonempty_string(yyjson_val *v){
    const char *s=yyjson_get_str(v);size_t start,n;
    return s&&vr_management_trim_unicode_space(s,yyjson_get_len(v),&start,&n)&&n;
}
static bool merge_kind(yyjson_mut_doc *d,yyjson_mut_val *root,yyjson_val *base,yyjson_val *update,
                       const char *kind_name,const char *key,const char *target,unsigned kind,size_t limit,
                       grounding *g,bool parallel,vr_error *e){
    memory_row rows[64]={0};
    normalized old_names[64]={0};
    yyjson_val *old_rows[64]={0};
    size_t count=0,old_count=0,i,n;yyjson_val *row;
    bool ok=false;
    yyjson_arr_foreach(yyjson_obj_get(base,kind_name),i,n,row){
        if(i==limit)break;
        rows[count].value=yyjson_val_mut_copy(d,row);
        if(!rows[count].value)goto oom;
        if(!norm_field(row,key,&rows[count].name,e))goto done;
        count++;
        if(parallel){
            old_rows[old_count]=row;
            if(!norm_field(row,key,&old_names[old_count],e))goto done;
            old_count++;
        }
    }
    yyjson_arr_foreach(yyjson_obj_get(update,kind_name),i,n,row){
        if(i>=limit*2U)break;
        if(!add_update(d,rows,&count,limit,kind,row,key,g,e))goto done;
    }
    if(parallel){
        for(i=0;i<count;i++){
            for(size_t j=0;j<old_count;j++){
                if(!same(&rows[i].name,&old_names[j]))continue;
                yyjson_val *original=yyjson_obj_get(old_rows[j],target);
                if(nonempty_string(original)){
                    if(!yyjson_mut_is_obj(rows[i].value)){fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation memory row");goto done;}
                    if(!put(d,rows[i].value,target,yyjson_val_mut_copy(d,original)))goto oom;
                }
                break; /* original find selects first matching base row */
            }
        }
    }
    yyjson_mut_val *array=yyjson_mut_arr(d);
    if(!array)goto oom;
    for(i=0;i<count;i++)if(!yyjson_mut_arr_append(array,rows[i].value))goto oom;
    if(!put(d,root,kind_name,array))goto oom;
    ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to merge translation memory");
done:
    for(i=0;i<64U;i++){vr_quality_normalized_clear(&rows[i].name);vr_quality_normalized_clear(&old_names[i]);}
    return ok;
}
bool vr_translation_memory_merge(const char *base_raw,size_t bn,const char *update_raw,size_t un,
                                  const vr_translation_rows *batch,uint64_t scene_id,bool parallel,
                                  yyjson_mut_doc **out,vr_error *e){
    *out=NULL;grounding g={0};yyjson_doc *base_doc=NULL,*update_doc=NULL;yyjson_mut_doc *d=NULL;
    bool ok=false;
    if(!prepare_grounding(batch,&g,e))return false;
    base_doc=vr_translation_memory_document(base_raw,bn,e);
    if(!base_doc)goto done;
    update_doc=vr_translation_memory_document(update_raw,un,e);
    if(!update_doc)goto done;
    yyjson_val *base=yyjson_doc_get_root(base_doc),*update=yyjson_doc_get_root(update_doc);
    d=make_base(base_doc,e);
    if(!d){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation memory");goto done;}
    yyjson_mut_val *root=yyjson_mut_doc_get_root(d);
    static const char *const fields[]={"topic","style_notes"};
    for(size_t i=0;i<2U;i++){
        field_text v;
        if(!field(update,fields[i],500U,&v)){fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation memory text");goto done;}
        yyjson_val *old=yyjson_obj_get(base,fields[i]);
        if(parallel&&nonempty_string(old)){
            /* No need to replace the clone when retaining prior canonical text. */
            continue;
        }
        if(v.len&&!put_field(d,root,fields[i],&v))goto oom;
    }
    if(!merge_kind(d,root,base,update,"characters","name","target_name",0U,32U,&g,parallel,e)||
       !merge_kind(d,root,base,update,"terminology","source","target",1U,64U,&g,parallel,e)||
       !merge_kind(d,root,base,update,"ambiguities","term","resolution",2U,32U,&g,parallel,e))goto done;
    field_text summary;
    if(!field(update,"scene_summary",1500U,&summary)||
       (!summary.len&&!field(yyjson_obj_get(update,"recent_scene"),"summary",1500U,&summary))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation scene summary");goto done;
    }
    if(summary.len){
        yyjson_mut_val *scene=yyjson_mut_obj(d);
        if(!scene||!put(d,scene,"scene_id",yyjson_mut_uint(d,scene_id?scene_id:1U))||
           !put_field(d,scene,"summary",&summary)||!put(d,root,"recent_scene",scene))goto oom;
    }
    if(!vr_translation_memory_result_fits(d,e))goto done;
    *out=d;ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to merge translation memory");
done:
    clear_grounding(&g);yyjson_doc_free(base_doc);yyjson_doc_free(update_doc);
    if(!ok)yyjson_mut_doc_free(d);
    return ok;
}
bool vr_translation_running_summary(yyjson_val *response,bool enabled,bool eligible,char **out,size_t *length,vr_error *e){
    *out=NULL;*length=0;
    const char *s="";size_t n=0;
    if(enabled&&eligible){
        yyjson_val *v=yyjson_obj_get(response,"updated_summary");
        if(yyjson_is_str(v)){
            s=yyjson_get_str(v);n=yyjson_get_len(v);size_t start,len;
            if(!vr_management_trim_unicode_space(s,n,&start,&len))return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation running summary");
            s+=start;n=len;
            int32_t i=0;size_t count=0;
            while(i<(int32_t)n&&count<2000U){
                UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
                if(cp<0)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation running summary");
                count++;
            }
            n=(size_t)i;
        }
    }
    char *copy=malloc(n+1U);
    if(!copy)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation running summary");
    memcpy(copy,s,n);copy[n]=0;*out=copy;*length=n;return true;
}
