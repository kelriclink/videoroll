#include "knowledge_import_coordinator.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/agent_verification.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define ROW_MAX 2000U
#define ERR_MAX 50U
#define ARRAY_MAX (32U*1024U*1024U)
#define VAL_MAX 524288U
typedef struct {
    yyjson_mut_doc *doc;
    yyjson_mut_val *ids,*errors;
    size_t imported,failed,skipped;
} summary;
static bool live(const atomic_bool *cancelled,vr_import_alive_fn alive,void *ctx){
    return (!cancelled||!atomic_load(cancelled))&&(!alive||alive(ctx));
}
static bool canonical_uuid(const char *s,size_t n,char out[37]){
    unsigned char bytes[16];
    if(!s||!vr_agent_uuid_parse(s,n,bytes))return false;
    static const char hex[]="0123456789abcdef";
    size_t at=0;
    for(size_t i=0;i<16U;i++){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=hex[bytes[i]>>4U];out[at++]=hex[bytes[i]&15U];
    }
    out[at]=0;return true;
}
/* Rust char means Unicode scalar, not UTF-8 byte. The callback is trusted
 * to return a bounded internal error string; only first 1000 scalars copied.
 * Any malformed UTF-8 within the prefix is infrastructure abort, not receipt.
 */
static bool error_add(summary *s,size_t row,const char *text,size_t length){
    s->failed++;
    if(s->failed>ERR_MAX)return true;
    if(!text||length>1024U*1024U)return false;
    size_t n=length>4000U?4000U:length;
    int32_t i=0;size_t scalars=0U;
    while(i<(int32_t)n&&scalars<1000U){
        UChar32 cp;U8_NEXT((const uint8_t *)text,i,(int32_t)n,cp);
        if(cp<0)return false;
        scalars++;
    }
    char position[16];int written=snprintf(position,sizeof(position),"%zu",row);
    yyjson_mut_val *error=yyjson_mut_obj(s->doc);
    return written>0&&(size_t)written<sizeof(position)&&error&&
           yyjson_mut_obj_add_val(s->doc,error,"row",yyjson_mut_strncpy(s->doc,position,(size_t)written))&&
           yyjson_mut_obj_add_val(s->doc,error,"error",yyjson_mut_strncpy(s->doc,text,(size_t)i))&&
           yyjson_mut_arr_append(s->errors,error);
}
static bool error_literal(summary *s,size_t row,const char *text){return error_add(s,row,text,strlen(text));}

int vr_test_import_coordinate(const char *format,const char *rows,size_t length,
                              const char *lang,size_t lang_length,const char *domain,size_t domain_length,
                              const atomic_bool *cancelled,vr_import_alive_fn alive,void *alive_context,
                              vr_import_row_fn invoke,void *invoke_context,char **receipt,const char **detail){
    if(!receipt||!detail)return 500;
    *receipt=NULL;*detail="internal server error";
    if(!format||!rows||!lang||!domain||!invoke||
       (strcmp(format,"json")&&strcmp(format,"csv")&&strcmp(format,"srt")))return 500;
    if(!live(cancelled,alive,alive_context)){*detail="knowledge import interrupted";return 503;}
    if(length>ARRAY_MAX){*detail="knowledge import coordinator exceeds bound";return 503;}
    yyjson_doc *input=yyjson_read(rows,length,0);
    yyjson_mut_doc *doc=NULL;char *raw=NULL,*prepared=NULL;
    int status=400;
    *detail="invalid input: JSON import must be an array or object with items array";
    if(!input)goto done;
    if(yyjson_doc_get_val_count(input)>VAL_MAX){status=503;*detail="knowledge import coordinator exceeds shape bound";goto done;}
    yyjson_val *array=yyjson_doc_get_root(input),*item;
    size_t i,n,parsed=0U;
    if(!yyjson_is_arr(array))goto done;
    yyjson_arr_foreach(array,i,n,item){
        if(!live(cancelled,alive,alive_context)){status=503;*detail="knowledge import interrupted";goto done;}
        if(yyjson_is_obj(item)){
            if(++parsed>ROW_MAX){*detail="invalid input: knowledge import contains more than 2000 items";goto done;}
        }else if(strcmp(format,"json")){*detail="knowledge import unexpected parsed row";goto done;}
    }
    status=500;*detail="internal server error";
    doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    summary s={.doc=doc,.ids=doc?yyjson_mut_arr(doc):NULL,.errors=doc?yyjson_mut_arr(doc):NULL};
    if(!root||!s.ids||!s.errors)goto done;
    yyjson_mut_doc_set_root(doc,root);
    size_t index=0U;
    yyjson_arr_foreach(array,i,n,item){
        if(!yyjson_is_obj(item))continue;
        ++index;
        if(!live(cancelled,alive,alive_context)){status=503;*detail="knowledge import interrupted";goto done;}
        size_t raw_len=0U;
        raw=yyjson_val_write(item,0,&raw_len);
        if(!raw)goto done;
        const char *row_detail=NULL;
        int code=vr_knowledge_import_prepare_row(raw,raw_len,lang,lang_length,domain,domain_length,cancelled,&prepared,&row_detail);
        free(raw);raw=NULL;
        if(code==204){s.skipped++;continue;}
        if(code==400){if(!error_literal(&s,index,row_detail))goto done;continue;}
        if(code!=200){status=code;*detail=row_detail;goto done;}
        if(!live(cancelled,alive,alive_context)){status=503;*detail="knowledge import interrupted";goto done;}
        vr_import_row_result result=invoke(invoke_context,prepared,strlen(prepared));
        if(!live(cancelled,alive,alive_context)||result.state==VR_IMPORT_ROW_ABORT){
            status=503;*detail="knowledge import interrupted; completed rows may already be committed";goto done;
        }
        if(result.state==VR_IMPORT_ROW_OK){
            char id[37];
            if(canonical_uuid(result.text,result.length,id)){
                yyjson_mut_val *v=yyjson_mut_strncpy(doc,id,36U);
                if(!v||!yyjson_mut_arr_append(s.ids,v))goto done;
                s.imported++;
            }else if(!error_literal(&s,index,"knowledge upsert missing id"))goto done;
        }else if(result.state==VR_IMPORT_ROW_ERROR){
            if(!error_add(&s,index,result.text,result.length))goto done;
        }else goto done;
        free(prepared);prepared=NULL;
    }
    if(!live(cancelled,alive,alive_context)){status=503;*detail="knowledge import interrupted";goto done;}
    if(s.imported+s.failed+s.skipped!=parsed)goto done;
    if(!yyjson_mut_obj_add_str(doc,root,"format",format)||
       !yyjson_mut_obj_add_uint(doc,root,"parsed",parsed)||
       !yyjson_mut_obj_add_uint(doc,root,"imported",s.imported)||
       !yyjson_mut_obj_add_uint(doc,root,"failed",s.failed)||
       !yyjson_mut_obj_add_uint(doc,root,"skipped",s.skipped)||
       !yyjson_mut_obj_add_val(doc,root,"ids",s.ids)||
       !yyjson_mut_obj_add_val(doc,root,"errors",s.errors))goto done;
    *receipt=yyjson_mut_write(doc,0,NULL);
    if(!*receipt)goto done;
    status=200;*detail="ready";
done:
    free(raw);free(prepared);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
    return status;
}
