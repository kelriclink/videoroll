#include "videoroll/subtitle_context_memory.h"

#include "yyjson.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <stdlib.h>
#include <string.h>

#define CONTEXT_TEXT_MAX 800U
#define CONTEXT_RESPONSE_LIMIT (4U * 1024U * 1024U)

typedef struct {char bytes[CONTEXT_TEXT_MAX*4U+1U];size_t length;} context_text;

static vr_json_value field(const vr_json_document *doc,vr_json_value object,const char *name) {
    return vr_json_object_get_last_value(doc,object,name);
}

/* Rust split_whitespace().join(" ").chars().take(max). Retain inserted
 * separator when it is the final truncated scalar, but not trailing input
 * whitespace. Embedded NUL and controls are data and lengths stay explicit. */
static context_text text_value(const vr_json_document *doc,vr_json_value value,
                               size_t max,bool collapse) {
    context_text out={0};
    const char *text;
    size_t length;
    if (max>CONTEXT_TEXT_MAX ||
        !vr_json_value_is_string(doc,value,&text,&length) || length>(size_t)INT32_MAX) return out;
    size_t count=0U;
    bool pending_separator=false;
    for (int32_t at=0;at<(int32_t)length && count<max;) {
        int32_t start=at;
        UChar32 cp;
        U8_NEXT((const uint8_t *)text,at,(int32_t)length,cp);
        if (cp<0) break; /* Parsed JSON is already valid UTF-8. */
        if (collapse && u_isUWhiteSpace(cp)) {
            if (count!=0U) pending_separator=true;
            continue;
        }
        if (pending_separator) {
            out.bytes[out.length++]=' ';++count;
            pending_separator=false;
            if (count==max) break;
        }
        size_t width=(size_t)(at-start);
        memcpy(out.bytes+out.length,text+start,width);out.length+=width;++count;
    }
    out.bytes[out.length]='\0';
    return out;
}
static context_text collapsed(const vr_json_document *doc,vr_json_value row,
                              const char *name,size_t max) {
    return text_value(doc,field(doc,row,name),max,true);
}
static bool add_text(yyjson_mut_doc *doc,yyjson_mut_val *obj,const char *name,
                     const context_text *text) {
    return yyjson_mut_obj_add_strncpy(doc,obj,name,text->bytes,text->length);
}
typedef struct {
    context_text values[8];
    size_t count;
} alias_scan;

static bool alias_visit(const vr_json_document *doc,vr_json_value item,size_t index,void *context) {
    (void)index;
    alias_scan *scan=context;
    context_text value=text_value(doc,item,120U,true);
    if (value.length==0U) return true;
    for(size_t i=0U;i<scan->count;++i)
        if (scan->values[i].length==value.length &&
            memcmp(scan->values[i].bytes,value.bytes,value.length)==0) return true;
    scan->values[scan->count++]=value;
    return scan->count<8U;
}
static bool character(yyjson_mut_doc *out,yyjson_mut_val *array,
                      const vr_json_document *doc,vr_json_value item,bool *valid) {
    context_text name=collapsed(doc,item,"name",120U),target=collapsed(doc,item,"target_name",120U);
    if (name.length==0U && target.length==0U) return true;
    *valid=true;
    context_text role=collapsed(doc,item,"role",240U),notes=collapsed(doc,item,"notes",500U);
    yyjson_mut_val *row=yyjson_mut_obj(out);
    if (row==NULL ||
        !add_text(out,row,"name",name.length==0U?&target:&name) ||
        !add_text(out,row,"target_name",&target) || !add_text(out,row,"role",&role) ||
        !add_text(out,row,"notes",&notes)) return false;
    vr_json_value list=field(doc,item,"aliases");
    if (vr_json_value_is_array(doc,list)) {
        alias_scan scan={0};
        (void)vr_json_array_visit(doc,list,alias_visit,&scan);
        if (scan.count!=0U) {
            yyjson_mut_val *aliases=yyjson_mut_obj_add_arr(out,row,"aliases");
            if (aliases==NULL) return false;
            for(size_t i=0U;i<scan.count;++i) {
                yyjson_mut_val *v=yyjson_mut_strncpy(out,scan.values[i].bytes,scan.values[i].length);
                if (v==NULL || !yyjson_mut_arr_append(aliases,v)) return false;
            }
        }
    }
    return yyjson_mut_arr_append(array,row);
}
static bool pair_row(yyjson_mut_doc *out,yyjson_mut_val *array,
                     const vr_json_document *doc,vr_json_value item,bool terms,bool *valid) {
    const char *first=terms?"source":"term",*second=terms?"target":"resolution";
    context_text a=collapsed(doc,item,first,160U),b=collapsed(doc,item,second,terms?160U:500U);
    if (a.length==0U || b.length==0U) return true;
    *valid=true;
    yyjson_mut_val *row=yyjson_mut_obj(out);
    if (row==NULL || !add_text(out,row,first,&a) || !add_text(out,row,second,&b)) return false;
    if (terms) {
        context_text meaning=collapsed(doc,item,"meaning",500U);
        if (!add_text(out,row,"meaning",&meaning)) return false;
    }
    return yyjson_mut_arr_append(array,row);
}
typedef enum {MEM_CHARACTER,MEM_TERM,MEM_AMBIGUITY} memory_kind;
typedef struct {
    yyjson_mut_doc *out;yyjson_mut_val *arr;memory_kind kind;
    size_t count,cap;bool failed;
} memory_scan;

static bool memory_visit(const vr_json_document *doc,vr_json_value item,size_t index,void *ctx) {
    (void)index;
    memory_scan *s=ctx;
    if (!vr_json_value_is_object(doc,item)) return true;
    bool valid=false;
    bool okay=s->kind==MEM_CHARACTER?character(s->out,s->arr,doc,item,&valid):
        pair_row(s->out,s->arr,doc,item,s->kind==MEM_TERM,&valid);
    if (!okay) {s->failed=true;return false;}
    if (valid) ++s->count;
    return s->count<s->cap;
}
static bool memory_array(yyjson_mut_doc *out,yyjson_mut_val *memory,
                         const vr_json_document *doc,vr_json_value value,
                         const char *name,memory_kind kind,size_t cap) {
    yyjson_mut_val *arr=yyjson_mut_obj_add_arr(out,memory,name);
    if (arr==NULL) return false;
    vr_json_value list=field(doc,value,name);
    if (!vr_json_value_is_array(doc,list)) return true;
    memory_scan scan={out,arr,kind,0U,cap,false};
    (void)vr_json_array_visit(doc,list,memory_visit,&scan);
    return !scan.failed;
}
static bool context_memory(yyjson_mut_doc *out,yyjson_mut_val *memory,
                           const vr_json_document *doc,vr_json_value value) {
    context_text topic=collapsed(doc,value,"topic",500U),style=collapsed(doc,value,"style_notes",500U);
    if (!yyjson_mut_obj_add_int(out,memory,"version",1) ||
        !add_text(out,memory,"topic",&topic) || !add_text(out,memory,"style_notes",&style) ||
        !memory_array(out,memory,doc,value,"characters",MEM_CHARACTER,32U) ||
        !memory_array(out,memory,doc,value,"terminology",MEM_TERM,64U) ||
        !memory_array(out,memory,doc,value,"ambiguities",MEM_AMBIGUITY,32U)) return false;
    vr_json_value scene=field(doc,value,"recent_scene");
    if (vr_json_value_is_object(doc,scene)) {
        context_text summary=collapsed(doc,scene,"summary",800U);
        if (summary.length!=0U) {
            int64_t id=1;
            if (!vr_json_value_i64(doc,field(doc,scene,"scene_id"),&id) || id<1) id=1;
            yyjson_mut_val *obj=yyjson_mut_obj_add_obj(out,memory,"recent_scene");
            if (obj==NULL || !yyjson_mut_obj_add_int(out,obj,"scene_id",id) ||
                !add_text(out,obj,"summary",&summary)) return false;
        }
    }
    return true;
}

bool vr_subtitle_context_memory_normalize(const vr_json_document *doc,vr_json_value value,
                                          char **out,vr_error *error) {
    vr_error_clear(error);
    if (out==NULL) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid context memory arguments");return false;}
    *out=NULL;
    yyjson_mut_doc *result=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *memory=result==NULL?NULL:yyjson_mut_obj(result);
    if (memory!=NULL) {
        yyjson_mut_doc_set_root(result,memory);
        if (context_memory(result,memory,doc,value)) *out=yyjson_mut_write(result,0U,NULL);
    }
    yyjson_mut_doc_free(result);
    if (*out!=NULL) return true;
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"subtitle context memory allocation failed");return false;
}

bool vr_subtitle_context_response(const vr_json_document *report,
                                  const char *job_id,const char *key,
                                  char **out,vr_error *error) {
    vr_error_clear(error);
    if (out!=NULL) *out=NULL;
    if (out==NULL || job_id==NULL || (key!=NULL && report==NULL)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle context arguments");return false;
    }
    yyjson_mut_doc *result=yyjson_mut_doc_new(NULL);
    if (result==NULL) goto failed;
    yyjson_mut_val *root=yyjson_mut_obj(result);
    if (root==NULL) goto failed;
    yyjson_mut_doc_set_root(result,root);
    vr_json_value raw=key==NULL?NULL:vr_json_root_value(report);
    context_text summary=text_value(report,field(report,raw,"summary"),500U,false);
    if (!yyjson_mut_obj_add_bool(result,root,"available",key!=NULL) ||
        !yyjson_mut_obj_add_strcpy(result,root,"job_id",job_id) ||
        (key!=NULL && !yyjson_mut_obj_add_strcpy(result,root,"key",key)) ||
        !add_text(result,root,"summary",&summary)) goto failed;
    yyjson_mut_val *memory=yyjson_mut_obj_add_obj(result,root,"memory");
    if (memory==NULL || !context_memory(result,memory,report,field(report,raw,"memory")) ||
        yyjson_mut_obj_add_arr(result,root,"affected_indices")==NULL) goto failed;
    size_t length=0U;
    *out=yyjson_mut_write(result,0U,&length);
    yyjson_mut_doc_free(result);
    if (*out==NULL || length>CONTEXT_RESPONSE_LIMIT) {
        free(*out);*out=NULL;
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"subtitle context response exceeds budget or allocation failed");
        return false;
    }
    return true;
failed:
    yyjson_mut_doc_free(result);
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"subtitle context response allocation failed");
    return false;
}
