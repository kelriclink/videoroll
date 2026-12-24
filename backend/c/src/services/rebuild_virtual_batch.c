#define _POSIX_C_SOURCE 200809L
#include "videoroll/rebuild_virtual_batch.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>
#define ROW_CAP 512U
#define TOTAL_TEXT_CAP (2U*1024U*1024U)
#define TOTAL_VECTOR_CAP 65536U
#define MODEL_CAP 4096U
#define BODY_CAP (4U*1024U*1024U)
#define EMBED_BIT 1U
#define SAVEPOINT_BIT 2U
#define UPDATE_BIT 4U
#define ROLLBACK_BIT 8U
#define RELEASE_BIT 16U
static bool equal(vr_embedding_text_span s,const char *x){size_t n=strlen(x);return s.data&&s.length==n&&!memcmp(s.data,x,n);}
static bool canonical(vr_embedding_text_span s){if(!s.data||s.length!=36U)return false;
    for(size_t i=0;i<s.length;i++){unsigned char c=(unsigned char)s.data[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;}
static bool model_valid(vr_embedding_text_span s){
    if(!s.data||s.length>MODEL_CAP||memchr(s.data,0,s.length))return false;
    for(int32_t i=0;i<(int32_t)s.length;){UChar32 cp;U8_NEXT((const uint8_t*)s.data,i,(int32_t)s.length,cp);if(cp<0)return false;}
    return true;
}
static bool charge(vr_embedding_text_span s,size_t *bytes){
    if(s.length>TOTAL_TEXT_CAP-*bytes)return false;
    *bytes+=s.length;return true;
}
static bool row_charge(const vr_rebuild_virtual_row *row,size_t *bytes){
    vr_embedding_text_span f[]={row->fields.kind,row->fields.term,row->fields.translation,row->fields.domain,row->fields.title,row->fields.content,row->fields.description};
    for(size_t i=0;i<sizeof(f)/sizeof(*f);i++)if(!charge(f[i],bytes))return false;
    if(row->alias_count>VR_EMBEDDING_TEXT_MAX_ALIASES||(row->alias_count&&!row->aliases))return false;
    for(size_t i=0;i<row->alias_count;i++)if(!charge(row->aliases[i],bytes))return false;
    return true;
}
static bool vector_accepted(const vr_embedding_vector *v,size_t expected,bool local){
    if(!v||v->count!=expected||expected<1U||expected>VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)return false;
    bool nonzero=false;
    for(size_t i=0;i<v->count;i++){
        uint32_t bits;memcpy(&bits,&v->values[i],sizeof(bits));
        if((bits&UINT32_C(0x7f800000))==UINT32_C(0x7f800000))return false;
        if(bits&UINT32_C(0x7fffffff))nonzero=true;
    }
    return !local||nonzero;
}
static char *hold(void){return strdup("{\"ready\":false,\"status\":0,\"detail\":\"fixture hold\"}");}
static bool id_add(yyjson_mut_doc *d,yyjson_mut_val *o,vr_embedding_text_span id){return yyjson_mut_obj_add_strncpy(d,o,"id",id.data,id.length);}
static bool trace_row(yyjson_mut_doc *d,yyjson_mut_val *rows,vr_embedding_text_span id,unsigned attempts){
    yyjson_mut_val *obj=yyjson_mut_obj(d);return obj&&id_add(d,obj,id)&&yyjson_mut_obj_add_uint(d,obj,"attempts",attempts)&&yyjson_mut_arr_append(rows,obj);
}
static bool error_row(yyjson_mut_doc *d,yyjson_mut_val *errors,vr_embedding_text_span id,const char *error){
    if(yyjson_mut_arr_size(errors)>=20U)return true;
    yyjson_mut_val *obj=yyjson_mut_obj(d);return obj&&id_add(d,obj,id)&&yyjson_mut_obj_add_str(d,obj,"error",error)&&yyjson_mut_arr_append(errors,obj);
}
static bool virtual_tuple(yyjson_mut_doc *d,yyjson_mut_val *tuples,vr_embedding_text_span id,const char *literal,const char *model,const char *hash){
    yyjson_mut_val *obj=yyjson_mut_obj(d);return obj&&id_add(d,obj,id)&&yyjson_mut_obj_add_strcpy(d,obj,"literal",literal)&&
        yyjson_mut_obj_add_strcpy(d,obj,"model",model)&&yyjson_mut_obj_add_strcpy(d,obj,"hash",hash)&&yyjson_mut_arr_append(tuples,obj);
}
char *vr_rebuild_virtual_batch(const vr_rebuild_virtual_input *in){
    if(!in||!in->selected_qualified||!in->load_qualified||in->row_count>ROW_CAP||(!in->rows&&in->row_count)||
       in->expected_dimensions<1U||in->expected_dimensions>VR_EMBEDDING_VECTOR_MAX_DIMENSIONS||!model_valid(in->model))return hold();
    bool local=equal(in->provider,"local");if(!local&&!equal(in->provider,"openai"))return hold();
    size_t bytes=0,vectors=0;
    for(size_t i=0;i<in->row_count;i++){
        if(!canonical(in->rows[i].id)||!row_charge(&in->rows[i],&bytes))return hold();
        for(size_t j=0;j<i;j++)if(!memcmp(in->rows[i].id.data,in->rows[j].id.data,36U))return hold();
    }
    char model[MODEL_CAP+8U];size_t key_n=in->provider.length+1U+in->model.length;
    memcpy(model,in->provider.data,in->provider.length);model[in->provider.length]=':';
    memcpy(model+in->provider.length+1U,in->model.data,in->model.length);model[key_n]='\0';
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return hold();
    yyjson_mut_val *root=yyjson_mut_obj(d),*trace=yyjson_mut_obj(d),*trace_rows=yyjson_mut_arr(d),*errors=yyjson_mut_arr(d),*tuples=yyjson_mut_arr(d);
    char *literal=NULL,*result=NULL;size_t updated=0,failed=0,skipped=0;bool commit_attempted=false,ready=false;
    if(!root||!trace||!trace_rows||!errors||!tuples)goto done;
    yyjson_mut_doc_set_root(d,root);
    if(!in->begin_ok)goto finish;
    for(size_t i=0;i<in->row_count;i++){
        const vr_rebuild_virtual_row *row=&in->rows[i];unsigned attempts=0;
        char hash[65],*text=NULL;size_t text_n=0;
        if(!vr_subtitle_embedding_text(&row->fields,row->aliases,row->alias_count,VR_EMBEDDING_ALIASES_REBUILD,&text,&text_n,hash))goto done;
        free(text);
        if(!text_n){++skipped;if(!trace_row(d,trace_rows,row->id,attempts))goto done;continue;}
        attempts|=EMBED_BIT;
        if(row->outcome==VR_KNOWLEDGE_VECTOR_UNAVAILABLE){++failed;
            if(!error_row(d,errors,row->id,"stage is not available: synthetic embedding unavailable")||!trace_row(d,trace_rows,row->id,attempts))goto done;
            continue;}
        if(row->outcome!=VR_KNOWLEDGE_VECTOR_RETURNED||!vector_accepted(row->vector,in->expected_dimensions,local)||
           row->vector->count>TOTAL_VECTOR_CAP-vectors)goto done;
        vectors+=row->vector->count;vr_error error;
        if(!vr_subtitle_embedding_vector_literal(row->vector,&literal,&error))goto done;
        attempts|=SAVEPOINT_BIT;
        if(!row->savepoint_ok){if(!trace_row(d,trace_rows,row->id,attempts))goto done;goto finish;}
        attempts|=UPDATE_BIT;
        if(row->update_error){
            attempts|=ROLLBACK_BIT;
            if(!row->rollback_ok){if(!trace_row(d,trace_rows,row->id,attempts))goto done;goto finish;}
            attempts|=RELEASE_BIT;
            if(!row->release_ok){if(!trace_row(d,trace_rows,row->id,attempts))goto done;goto finish;}
            ++failed;if(!error_row(d,errors,row->id,"synthetic row update failure"))goto done;
        }else{
            attempts|=RELEASE_BIT;
            if(!row->release_ok){if(!trace_row(d,trace_rows,row->id,attempts))goto done;goto finish;}
            if(row->affected>0U){++updated;if(!virtual_tuple(d,tuples,row->id,literal,model,hash))goto done;}
            else{++failed;if(!error_row(d,errors,row->id,"knowledge row disappeared during rebuild"))goto done;}
        }
        free(literal);literal=NULL;if(!trace_row(d,trace_rows,row->id,attempts))goto done;
    }
    commit_attempted=true;ready=in->commit_ok;
finish:
    if(!yyjson_mut_obj_add_bool(d,root,"ready",ready)||!yyjson_mut_obj_add_uint(d,root,"status",ready?0U:500U)||
       !yyjson_mut_obj_add_bool(d,trace,"begin_attempted",true)||!yyjson_mut_obj_add_bool(d,trace,"commit_attempted",commit_attempted)||
       !yyjson_mut_obj_add_val(d,trace,"rows",trace_rows)||!yyjson_mut_obj_add_val(d,root,"trace",trace))goto done;
    if(ready){yyjson_mut_val *summary=yyjson_mut_obj(d);
        if(!summary||!yyjson_mut_obj_add_uint(d,summary,"total",in->row_count)||!yyjson_mut_obj_add_uint(d,summary,"updated",updated)||
           !yyjson_mut_obj_add_uint(d,summary,"failed",failed)||!yyjson_mut_obj_add_uint(d,summary,"skipped",skipped)||
           !yyjson_mut_obj_add_strcpy(d,summary,"embedding_model",model)||!yyjson_mut_obj_add_uint(d,summary,"dimensions",in->expected_dimensions)||
           !yyjson_mut_obj_add_val(d,summary,"errors",errors)||!yyjson_mut_obj_add_val(d,root,"summary",summary)||
           !yyjson_mut_obj_add_val(d,root,"virtual_committed",tuples))goto done;
    }else if(!yyjson_mut_obj_add_str(d,root,"detail","internal server error"))goto done;
    size_t n=0;result=yyjson_mut_write(d,0,&n);if(n>BODY_CAP){free(result);result=NULL;}
done:
    free(literal);yyjson_mut_doc_free(d);return result?result:hold();
}
