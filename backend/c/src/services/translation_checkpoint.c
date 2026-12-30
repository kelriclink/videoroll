#include "videoroll/translation_checkpoint.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define MAX_ROWS 1024U
#define CONTEXT_LIMIT (16U*1024U*1024U)
#define CHECKPOINT_LIMIT (8U*1024U*1024U)
static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
static yyjson_doc *canonical(const char *raw,size_t n,size_t max,vr_error *e){
    vr_json_document *source=NULL;char *json=NULL;size_t length=0;yyjson_doc *doc=NULL;
    if(vr_json_parse(raw,n,max,&source,e)&&vr_json_write_canonical(source,max,&json,&length,e))
        doc=yyjson_read(json,length,0);
    free(json);vr_json_document_free(source);return doc;
}
static bool put(yyjson_mut_doc *d,yyjson_mut_val *o,const char *name,yyjson_mut_val *v){
    yyjson_mut_val *key=yyjson_mut_strcpy(d,name);return key&&v&&yyjson_mut_obj_put(o,key,v);
}
static bool number(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,uint64_t n){
    return put(d,o,key,yyjson_mut_uint(d,n));
}
static bool string(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,const char *s,size_t n){
    return put(d,o,key,yyjson_mut_strncpy(d,s,n));
}
static bool utf8_count(const char *s,size_t n,size_t limit){
    if(!s||n>INT32_MAX)return false;
    int32_t i=0;size_t count=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0||++count>limit)return false;}
    return true;
}
static uint64_t get_uint(yyjson_val *obj,const char *name,uint64_t fallback){
    yyjson_val *v=yyjson_obj_get(obj,name);return yyjson_is_uint(v)?yyjson_get_uint(v):fallback;
}
static uint64_t mut_uint(yyjson_mut_val *obj,const char *name,uint64_t fallback){
    yyjson_mut_val *v=yyjson_mut_obj_get(obj,name);return yyjson_mut_is_uint(v)?yyjson_mut_get_uint(v):fallback;
}
bool vr_translation_sub_batch_context(const char *raw,size_t n,size_t start,size_t end,
                                      const char *summary,size_t sn,yyjson_mut_doc **out,vr_error *e){
    *out=NULL;vr_error_clear(e);
    if(!raw||!n||n>CONTEXT_LIMIT||start>=end||end>MAX_ROWS||sn>CONTEXT_LIMIT||(sn&&!utf8_count(summary,sn,SIZE_MAX)))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation sub-batch context");
    yyjson_doc *parent=canonical(raw,n,CONTEXT_LIMIT,e);
    if(!parent)return false;
    yyjson_mut_doc *d=yyjson_doc_mut_copy(parent,NULL);
    bool ok=false;
    if(!d)goto oom;
    yyjson_val *root=yyjson_doc_get_root(parent);
    yyjson_mut_val *copy=yyjson_mut_doc_get_root(d);
    if(!yyjson_is_obj(root)){ok=true;goto done;}
    yyjson_mut_val *constraints=yyjson_mut_arr(d);
    if(!constraints)goto oom;
    size_t i,m;yyjson_val *row;
    yyjson_arr_foreach(yyjson_obj_get(root,"translation_constraints"),i,m,row){
        yyjson_mut_val *ids=yyjson_mut_arr(d);
        if(!ids)goto oom;
        size_t j,k;yyjson_val *id;
        yyjson_arr_foreach(yyjson_obj_get(row,"applies_to_blocks"),j,k,id){
            if(!yyjson_is_uint(id))continue;
            uint64_t value=yyjson_get_uint(id);
            if(value>start&&value<=end&&!yyjson_mut_arr_append(ids,yyjson_mut_uint(d,value-start)))goto oom;
        }
        if(!yyjson_mut_arr_size(ids))continue;
        yyjson_mut_val *item=yyjson_val_mut_copy(d,row);
        if(!item||!put(d,item,"applies_to_blocks",ids)||!yyjson_mut_arr_append(constraints,item))goto oom;
    }
    if(!put(d,copy,"translation_constraints",constraints))goto oom;
    yyjson_val *parent_context=yyjson_obj_get(root,"context");
    uint64_t global=get_uint(yyjson_obj_get(parent_context,"batch"),"segment_start",1U);
    if(global>UINT64_MAX-end)goto invalid;
    uint64_t first=global+start,last=global+end-1U;
    yyjson_mut_val *ctx=yyjson_mut_obj_get(copy,"context");
    if(yyjson_mut_is_obj(ctx)){
        yyjson_mut_val *batch=yyjson_mut_obj_get(ctx,"batch");
        if(!batch||yyjson_mut_is_null(batch)){
            batch=yyjson_mut_obj(d);if(!put(d,ctx,"batch",batch))goto oom;
        }
        if(!yyjson_mut_is_obj(batch))goto invalid;
        if(!number(d,batch,"segment_start",first)||!number(d,batch,"segment_end",last))goto oom;
        yyjson_mut_val *scene=yyjson_mut_obj_get(ctx,"scene");
        /* Rust mutable Value indexing creates a null slot for a missing key,
         * even when as_object_mut() subsequently returns None. */
        if(!scene){
            scene=yyjson_mut_null(d);if(!put(d,ctx,"scene",scene))goto oom;
        }
        if(yyjson_mut_is_obj(scene)){
            uint64_t offset=mut_uint(scene,"batch_offset",0U);
            if(offset>UINT64_MAX-start)goto invalid;
            if(!number(d,scene,"batch_offset",offset+start)||!number(d,scene,"batch_count",end-start))goto oom;
        }
        yyjson_val *boundaries=yyjson_obj_get(parent_context,"scene_boundaries");
        if(yyjson_is_arr(boundaries)){
            yyjson_mut_val *filtered=yyjson_mut_arr(d);
            if(!filtered)goto oom;
            yyjson_mut_val *new_scene=NULL;
            yyjson_arr_foreach(boundaries,i,m,row){
                yyjson_val *a=yyjson_obj_get(row,"segment_start"),*b=yyjson_obj_get(row,"segment_end");
                if(!yyjson_is_uint(a)||!yyjson_is_uint(b))continue;
                uint64_t lo=yyjson_get_uint(a),hi=yyjson_get_uint(b);
                if(lo>last||hi<first)continue;
                uint64_t begin=lo>first?lo:first,finish=hi<last?hi:last;
                if(begin>finish||finish-begin==UINT64_MAX)goto invalid;
                yyjson_mut_val *item=yyjson_val_mut_copy(d,row);
                if(!item||!number(d,item,"batch_start",begin)||!number(d,item,"batch_end",finish)||
                   !yyjson_mut_arr_append(filtered,item))goto oom;
                if(!new_scene){
                    /* yyjson values cannot belong to two containers; make a
                     * distinct copy of first filtered boundary for scene. */
                    new_scene=yyjson_mut_val_mut_copy(d,item);
                    if(!new_scene||!number(d,new_scene,"batch_offset",first>lo?first-lo:0U)||
                       !number(d,new_scene,"batch_count",finish-begin+1U))goto oom;
                }
            }
            if(new_scene&&!put(d,ctx,"scene",new_scene))goto oom;
            if(!put(d,ctx,"scene_boundaries",filtered))goto oom;
        }
        if(sn&&!string(d,ctx,"running_summary",summary,sn))goto oom;
    }
    yyjson_val *examples=yyjson_obj_get(root,"translation_examples");
    if(yyjson_is_arr(examples)){
        yyjson_mut_val *selected=yyjson_mut_arr(d);
        if(!selected)goto oom;
        yyjson_arr_foreach(examples,i,m,row){
            bool matches=false;size_t j,k;yyjson_val *id;
            yyjson_arr_foreach(yyjson_obj_get(row,"applies_to_blocks"),j,k,id){
                if(yyjson_is_uint(id)&&yyjson_get_uint(id)>=first&&yyjson_get_uint(id)<=last){matches=true;break;}
            }
            if(matches){
                yyjson_mut_val *item=yyjson_val_mut_copy(d,row);
                if(!item||!yyjson_mut_arr_append(selected,item))goto oom;
            }
        }
        if(!put(d,copy,"translation_examples",selected))goto oom;
    }
    ok=true;goto done;
invalid:
    fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation context coordinates");goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation sub-batch context");
done:
    yyjson_doc_free(parent);
    if(ok)*out=d;else yyjson_mut_doc_free(d);
    return ok;
}
static bool equal_key(yyjson_val *v,const char *key){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(key)&&!memcmp(yyjson_get_str(v),key,strlen(key));
}
static bool unique_keys(yyjson_val *obj,const char *const keys[],size_t count){
    unsigned seen=0;size_t i,n;yyjson_val *key,*v;
    yyjson_obj_foreach(obj,i,n,key,v){
        for(size_t k=0;k<count;k++)if(equal_key(key,keys[k])){
            unsigned mask=1U<<k;
            if(seen&mask)return false;
            seen|=mask;break;
        }
    }
    return true;
}
static yyjson_val *checkpoint_field(yyjson_val *obj,const char *key,size_t index){
    return yyjson_is_arr(obj)?yyjson_arr_get(obj,index):yyjson_obj_get(obj,key);
}
static bool valid_checkpoint(yyjson_val *obj,vr_translation_checkpoint_kind kind,unsigned parallelism,
                             const char *fingerprint,size_t fn,size_t rows){
    const char *array_key=kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?"rows":"translated";
    const char *update_key=kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?"update":"memory";
    const char *const keys[]={"revision","fingerprint",array_key,update_key,"summary"};
    if(yyjson_is_obj(obj)){
        if(!unique_keys(obj,keys,5U))return false;
    }else if(yyjson_is_arr(obj)){
        /* serde derived struct visitor also accepts positional sequences;
         * preserve the same required fields/defaults and extra-field rejection. */
        size_t n=yyjson_arr_size(obj);
        if(n>5U||n<(kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?5U:3U))return false;
    }else return false;
    yyjson_val *revision=checkpoint_field(obj,"revision",0U),*identity=checkpoint_field(obj,"fingerprint",1U);
    uint64_t expected=kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?2U:
        kind==VR_TRANSLATION_CHECKPOINT_OVERVIEW?1U:parallelism>1U?9U:8U;
    if(!yyjson_is_uint(revision)||yyjson_get_uint(revision)!=expected||!yyjson_is_str(identity)||
       yyjson_get_len(identity)!=fn||(fn&&memcmp(yyjson_get_str(identity),fingerprint,fn)))return false;
    yyjson_val *array=checkpoint_field(obj,array_key,2U),*update=checkpoint_field(obj,update_key,3U),*summary=checkpoint_field(obj,"summary",4U);
    if(!yyjson_is_arr(array)||(kind!=VR_TRANSLATION_CHECKPOINT_OVERVIEW&&yyjson_arr_size(array)!=rows))return false;
    if(kind==VR_TRANSLATION_CHECKPOINT_PARTIAL&&(!update||!summary))return false;
    if(summary&&!yyjson_is_str(summary))return false;
    if(kind==VR_TRANSLATION_CHECKPOINT_OVERVIEW&&!yyjson_get_len(summary))return false;
    size_t i,n;yyjson_val *item;
    yyjson_arr_foreach(array,i,n,item){
        const char *text=yyjson_get_str(item);size_t len=yyjson_get_len(item);
        if(!text)return false;
        if(kind==VR_TRANSLATION_CHECKPOINT_PARTIAL){
            if(!utf8_count(text,len,6000U))return false;
        }else{
            size_t start,trimmed;
            if(kind!=VR_TRANSLATION_CHECKPOINT_OVERVIEW&&
               (!vr_management_trim_unicode_space(text,len,&start,&trimmed)||!trimmed))return false;
        }
    }
    return true;
}
bool vr_translation_checkpoint_restore(const char *raw,size_t n,vr_translation_checkpoint_kind kind,
                                       bool resume,unsigned parallelism,const char *fingerprint,size_t fn,
                                       size_t rows,bool *accepted,yyjson_mut_doc **out,vr_error *e){
    *accepted=false;*out=NULL;vr_error_clear(e);
    if(rows>MAX_ROWS||fn>CHECKPOINT_LIMIT||(fn&&!utf8_count(fingerprint,fn,SIZE_MAX))||
       (kind!=VR_TRANSLATION_CHECKPOINT_PARTIAL&&kind!=VR_TRANSLATION_CHECKPOINT_FINAL&&kind!=VR_TRANSLATION_CHECKPOINT_OVERVIEW))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation checkpoint request");
    if(!resume||!raw||!n||n>CHECKPOINT_LIMIT)return true;
    yyjson_read_err read_err={0};
    yyjson_doc *parsed=yyjson_read_opts((char *)(void *)raw,n,0,NULL,&read_err);
    if(!parsed){
        if(read_err.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to parse translation checkpoint");
        return true;
    }
    bool valid=valid_checkpoint(yyjson_doc_get_root(parsed),kind,parallelism,fingerprint,fn,rows);
    yyjson_doc_free(parsed);
    if(!valid)return true;
    /* Normalize nested arbitrary Value fields to serde_json last-key behavior
     * only after checking duplicate known struct fields on the raw JSON. */
    parsed=canonical(raw,n,CHECKPOINT_LIMIT,e);
    if(!parsed){
        if(e->code==VR_ERROR_OUT_OF_MEMORY)return false;
        vr_error_clear(e);return true;
    }
    yyjson_val *obj=yyjson_doc_get_root(parsed);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);bool ok=false;
    if(!doc)goto oom;
    yyjson_mut_val *root=yyjson_mut_obj(doc);
    if(!root)goto oom;
    yyjson_mut_doc_set_root(doc,root);
    const char *array_key=kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?"rows":"translated";
    const char *update_key=kind==VR_TRANSLATION_CHECKPOINT_PARTIAL?"update":"memory";
    const char *const keys[]={"revision","fingerprint",array_key,update_key,"summary"};
    for(size_t i=0;i<5U;i++){
        yyjson_val *source=checkpoint_field(obj,keys[i],i);
        yyjson_mut_val *v=source?yyjson_val_mut_copy(doc,source):i==3U?yyjson_mut_null(doc):yyjson_mut_strcpy(doc,"");
        if(!put(doc,root,keys[i],v))goto oom;
    }
    *accepted=true;*out=doc;ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to copy translation checkpoint");
done:
    yyjson_doc_free(parsed);if(!ok)yyjson_mut_doc_free(doc);return ok;
}
bool vr_translation_checkpoint_new_partial(const char *fingerprint,size_t fn,size_t rows,yyjson_mut_doc **out,vr_error *e){
    *out=NULL;
    if(rows>MAX_ROWS||fn>CHECKPOINT_LIMIT||(fn&&!utf8_count(fingerprint,fn,SIZE_MAX)))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation checkpoint request");
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)goto oom;
    yyjson_mut_val *root=yyjson_mut_obj(d),*array=yyjson_mut_arr(d);
    if(!root||!array)goto oom;
    yyjson_mut_doc_set_root(d,root);
    for(size_t i=0;i<rows;i++)if(!yyjson_mut_arr_append(array,yyjson_mut_strcpy(d,"")))goto oom;
    if(!number(d,root,"revision",2U)||!string(d,root,"fingerprint",fingerprint?fingerprint:"",fn)||
       !put(d,root,"rows",array)||!put(d,root,"update",yyjson_mut_null(d))||!string(d,root,"summary","",0U))goto oom;
    *out=d;return true;
oom:
    yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation checkpoint");
}
