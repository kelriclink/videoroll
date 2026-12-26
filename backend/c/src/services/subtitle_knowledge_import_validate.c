#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_knowledge_import_rows.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define KNOWLEDGE_IMPORT_ROWS 2000U
#define KNOWLEDGE_IMPORT_SHAPE_MAX 524288U
#define KNOWLEDGE_IMPORT_NO_EFFECT "knowledge import requires parser, embedding and persistence parity"
typedef struct {
    const char *file;size_t file_len;
    char filename[256],format[21],lang[41],domain[201];
    size_t format_len,lang_len,domain_len;
    const char *detail;
    const atomic_bool *cancelled;
    bool file_present;
} form;
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool utf8(const char *raw,size_t length){
    if(!raw||length>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)length;){UChar32 cp;U8_NEXT((const uint8_t*)raw,i,(int32_t)length,cp);if(cp<0)return false;}
    return true;
}
/* Multer text fields decode UTF-8 lossily. Limit decoded bytes, never
 * retain a prefix. A conservative raw oversize refusal is documented. */
static bool field_text(char *out,size_t capacity,size_t *stored,const char *bytes,size_t length) {
    if(length>=capacity)return false;
    size_t used=0;
    for(int32_t i=0;i<(int32_t)length;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)bytes,i,(int32_t)length,cp);
        const char *s=cp<0?"\xef\xbf\xbd":bytes+start;size_t n=cp<0?3U:(size_t)(i-start);
        if(n>=capacity-used)return false;
        memcpy(out+used,s,n);used+=n;
    }
    out[used]='\0';*stored=used;return true;
}
static int field(void *context,const char *name,const char *filename,bool filename_present,const char *data,size_t length){
    form *f=context;
    if(!strcmp(name,"file")&&!f->file_present){
        const char *n=filename_present?filename:"knowledge";
        if(length>VR_KNOWLEDGE_IMPORT_FILE_MAX){f->detail="invalid input: knowledge import file exceeds 5 MiB";return 400;}
        if(strlen(n)>=sizeof(f->filename)){f->detail="invalid input: knowledge import form field too long";return 400;}
        memcpy(f->filename,n,strlen(n)+1U);f->file=data;f->file_len=length;f->file_present=true;return 200;
    }
    bool okay;
    if(!strcmp(name,"import_format"))okay=field_text(f->format,sizeof(f->format),&f->format_len,data,length);
    else if(!strcmp(name,"target_lang"))okay=field_text(f->lang,sizeof(f->lang),&f->lang_len,data,length);
    else if(!strcmp(name,"domain"))okay=field_text(f->domain,sizeof(f->domain),&f->domain_len,data,length);
    else {f->detail="invalid input: unexpected knowledge import form field";return 400;}
    if(!okay){f->detail="invalid input: knowledge import form field too long";return 400;}
    return 200;
}
static bool eq_ascii_lower(const char *s,size_t n,const char *lower){
    if(strlen(lower)!=n)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];if(c>='A'&&c<='Z')c=(unsigned char)(c+('a'-'A'));
        if(c!=(unsigned char)lower[i])return false;
    }
    return true;
}
static const char *format_resolve(const form *f){
    size_t start=0,n=0;
    if(!vr_management_trim_unicode_space(f->format,f->format_len,&start,&n))return NULL;
    const char *s=f->format+start;
    if(!n||eq_ascii_lower(s,n,"auto")){
        const char *end=f->filename+strlen(f->filename);
        while(end>f->filename&&end[-1]=='/')--end;
        const char *base=end;
        while(base>f->filename&&base[-1]!='/')--base;
        const char *dot=end;
        while(dot>base&&dot[-1]!='.')--dot;
        if(dot==base||dot==base+1U)return NULL;
        s=dot;n=(size_t)(end-dot);
    }
    if(eq_ascii_lower(s,n,"json"))return "json";
    if(eq_ascii_lower(s,n,"csv"))return "csv";
    if(eq_ascii_lower(s,n,"srt"))return "srt";
    return NULL;
}
static bool value_depth(yyjson_val *value,unsigned ancestors,const atomic_bool *cancelled,bool *uncertain){
    if(!alive(cancelled))return false;
    if(yyjson_is_num(value)){
        double n=yyjson_get_num(value);
        if(n>1e308||n< -1e308)*uncertain=true;
    }
    if(!yyjson_is_obj(value)&&!yyjson_is_arr(value))return true;
    if(ancestors>=127U)return false;
    size_t i,n;yyjson_val *k,*v;
    if(yyjson_is_arr(value)){yyjson_arr_foreach(value,i,n,v)if(!value_depth(v,ancestors+1U,cancelled,uncertain))return false;}
    else {yyjson_obj_foreach(value,i,n,k,v)if(!value_depth(v,ancestors+1U,cancelled,uncertain))return false;}
    return true;
}
static bool key_is(yyjson_val *v,const char *key){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(key)&&!memcmp(yyjson_get_str(v),key,strlen(key));
}
/* Only errors proven to precede Rust create()'s first external/DB
 * operation can enter a zero-effect receipt. Near-bound confidence
 * conversions are deliberately held (C and Rust float rounding need not
 * agree); exact type/kind/source errors use fixed original messages. */
static bool qualified_error(yyjson_val *row,const char *detail){
    static const char *fixed[]={
        "invalid input: knowledge import item schema invalid",
        "invalid input: item_type must be term or document",
        "invalid input: term is required for term items",
        "invalid input: translation is required for term items",
        "invalid input: title or content is required for document items"
    };
    if(!detail)return false;
    for(size_t i=0;i<sizeof(fixed)/sizeof(*fixed);i++)if(!strcmp(detail,fixed[i]))return true;
    yyjson_val *k,*v,*confidence=NULL;size_t i,n;
    yyjson_obj_foreach(row,i,n,k,v)if(key_is(k,"confidence"))confidence=v;
    /* Rust checks confidence before sources. Even if the C conversion
     * landed inside [0,1], do not claim a sources error when an explicit
     * confidence may have rounded differently in Rust. */
    if(!strcmp(detail,"invalid input: sources must contain objects"))return !confidence;
    if(strcmp(detail,"invalid input: confidence must be between 0 and 1")||
       !yyjson_is_num(confidence))return false;
    double value=yyjson_get_num(confidence);
    return value< -1e-6||value>1.000001;
}
/* No DB, config, provider or callback exists on this path. Do not
 * serialize a receipt until every parsed row proves skipped/invalid;
 * any eligible or uncertain row holds the ENTIRE batch at 501. */
static int zero_effect_receipt(const char *format,const form *f,yyjson_val *entries,
                               size_t parsed,char **response,const char **detail){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL,*errors=doc?yyjson_mut_arr(doc):NULL;
    size_t skipped=0,failed=0,index=0,i,n;
    int status=500;
    *detail="internal server error";
    if(!root||!errors)goto done;
    yyjson_mut_doc_set_root(doc,root);
    yyjson_val *row;
    if(entries){
        yyjson_arr_foreach(entries,i,n,row){
            if(!yyjson_is_obj(row))continue;
            ++index;
            if(!alive(f->cancelled)){status=503;*detail="knowledge import interrupted";goto done;}
            size_t len=0;char *raw=yyjson_val_write(row,0,&len);
            if(!raw)goto done;
            char *prepared=NULL;const char *row_detail=NULL;
            int code=vr_knowledge_import_prepare_row(raw,len,f->lang,f->lang_len,
                     f->domain,f->domain_len,f->cancelled,&prepared,&row_detail);
            free(raw);free(prepared);
            if(code==204){++skipped;continue;}
            if(!alive(f->cancelled)){status=503;*detail="knowledge import interrupted";goto done;}
            if(code!=400||!qualified_error(row,row_detail)){
                status=501;*detail=KNOWLEDGE_IMPORT_NO_EFFECT;goto done;
            }
            if(++failed<=50U){
                char position[16];int written=snprintf(position,sizeof(position),"%zu",index);
                yyjson_mut_val *item=yyjson_mut_obj(doc);
                if(written<=0||(size_t)written>=sizeof(position)||!item||
                   !yyjson_mut_obj_add_strcpy(doc,item,"row",position)||
                   !yyjson_mut_obj_add_strcpy(doc,item,"error",row_detail)||
                   !yyjson_mut_arr_append(errors,item))goto done;
            }
        }
    }
    if(index!=parsed||!yyjson_mut_obj_add_strcpy(doc,root,"format",format)||
       !yyjson_mut_obj_add_uint(doc,root,"parsed",parsed)||
       !yyjson_mut_obj_add_uint(doc,root,"imported",0U)||
       !yyjson_mut_obj_add_uint(doc,root,"failed",failed)||
       !yyjson_mut_obj_add_uint(doc,root,"skipped",skipped)||
       !yyjson_mut_obj_add_val(doc,root,"ids",yyjson_mut_arr(doc))||
       !yyjson_mut_obj_add_val(doc,root,"errors",errors))goto done;
    if(!alive(f->cancelled)){status=503;*detail="knowledge import interrupted";goto done;}
    *response=yyjson_mut_write(doc,0,NULL);
    if(*response){status=200;*detail=NULL;}
done:
    yyjson_mut_doc_free(doc);return status;
}
static int json_read(const char *s,size_t n,const form *f,char **response,const char **detail){
    yyjson_doc *doc=yyjson_read(s,n,0);
    if(!doc){*detail="invalid input: invalid knowledge import JSON";return 400;}
    yyjson_val *root=yyjson_doc_get_root(doc),*entries=root,*k,*v;size_t i,count;
    int status=501;bool uncertain=false;
    if(!value_depth(root,0U,f->cancelled,&uncertain)){*detail="invalid input: invalid knowledge import JSON";status=400;goto done;}
    if(yyjson_is_obj(root)){
        yyjson_obj_foreach(root,i,count,k,v)if(key_is(k,"items"))entries=v;
    }
    if(!yyjson_is_arr(entries)){*detail="invalid input: JSON import must be an array or object with items array";status=400;goto done;}
    size_t objects=0;
    yyjson_arr_foreach(entries,i,count,v){
        if(!alive(f->cancelled))goto done;
        if(yyjson_is_obj(v)&&++objects>KNOWLEDGE_IMPORT_ROWS){*detail="invalid input: knowledge import contains more than 2000 items";status=400;goto done;}
    }
    if(!uncertain&&yyjson_doc_get_val_count(doc)<=KNOWLEDGE_IMPORT_SHAPE_MAX)
        status=zero_effect_receipt("json",f,entries,objects,response,detail);
done:
    yyjson_doc_free(doc);return status;
}
int vr_knowledge_import_validate(const char *boundary,const char *body,size_t length,
                                  const atomic_bool *cancelled,char **response,const char **detail){
    if(!response||!detail)return 500;
    *response=NULL;*detail=KNOWLEDGE_IMPORT_NO_EFFECT;
    if(!alive(cancelled)){*detail="knowledge import interrupted";return 503;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){*detail="conflict: V1 knowledge writes disabled";return 409;}
    if(length>VR_KNOWLEDGE_IMPORT_BODY_MAX){*detail="payload too large: knowledge import request exceeds bounded limit";return 413;}
    form f={.format="auto",.format_len=4U,.lang="zh",.lang_len=2U,.cancelled=cancelled};
    int status=vr_multipart_visit_fields(boundary,body,length,VR_KNOWLEDGE_IMPORT_BODY_MAX,cancelled,field,&f);
    if(status!=200){*detail=f.detail?f.detail:status==413?"payload too large: knowledge import headers exceed bound":status==503?"knowledge import interrupted":"invalid input: invalid knowledge import multipart";return status;}
    if(!f.file_present){*detail="invalid input: knowledge import file missing";return 400;}
    const char *format=format_resolve(&f);
    if(!format){*detail="invalid input: knowledge import format must be csv, json, or srt";return 400;}
    const char *data=f.file;size_t n=f.file_len;
    if(n>=3U&&!memcmp(data,"\xef\xbb\xbf",3U)){data+=3U;n-=3U;}
    if(!utf8(data,n)){*detail="invalid input: knowledge import file must be UTF-8";return 400;}
    status=501;
    if(!strcmp(format,"json"))status=json_read(data,n,&f,response,detail);
    if(!strcmp(format,"csv")||!strcmp(format,"srt")){
        /* Validate/count the complete file before any receipt. Nonempty
         * SRT produces eligible document rows, so it always holds. */
        size_t count=0;
        int parsed=vr_knowledge_import_rows(format,f.filename,f.file,f.file_len,
             f.lang,f.lang_len,f.domain,f.domain_len,cancelled,NULL,&count,detail);
        if(parsed!=200)status=parsed;
        else if(!count)status=zero_effect_receipt(format,&f,NULL,0U,response,detail);
        else if(!strcmp(format,"csv")){
            char *rows=NULL;size_t again=0;
            parsed=vr_knowledge_import_rows(format,f.filename,f.file,f.file_len,
                 f.lang,f.lang_len,f.domain,f.domain_len,cancelled,&rows,&again,detail);
            yyjson_doc *doc=parsed==200&&rows&&count==again?yyjson_read(rows,strlen(rows),0):NULL;
            if(doc&&yyjson_doc_get_val_count(doc)<=KNOWLEDGE_IMPORT_SHAPE_MAX&&
               yyjson_is_arr(yyjson_doc_get_root(doc)))
                status=zero_effect_receipt(format,&f,yyjson_doc_get_root(doc),count,response,detail);
            else *detail=KNOWLEDGE_IMPORT_NO_EFFECT;
            yyjson_doc_free(doc);free(rows);
        }else *detail=KNOWLEDGE_IMPORT_NO_EFFECT;
    }
    if(!alive(cancelled)){free(*response);*response=NULL;*detail="knowledge import interrupted";return 503;}
    return status;
}

void vr_knowledge_import_batch_clear(vr_knowledge_import_batch *b){
    if(b){yyjson_doc_free(b->rows);memset(b,0,sizeof(*b));}
}
/* Rust materializes serde_json::Value before typed import rows. Each
 * object is last-wins, recursively (including arbitrary source metadata),
 * unlike direct typed Upsert duplicate-field rejection. Canonicalize on the
 * private import path only. Keep the existing 128-member per-object bound,
 * whole-input shape/depth proof, and cancellation checks; yyjson put uses
 * decoded key byte lengths so e.g. "name" and "\\u006eame" replace one
 * another without treating embedded NUL as a terminator. */
static yyjson_mut_val *value_copy_last(yyjson_mut_doc *doc,yyjson_val *v,unsigned depth,
    const atomic_bool *cancel,bool *held){
    if(!alive(cancel)||depth>127U){*held=true;return NULL;}
    if(yyjson_is_arr(v)){
        yyjson_mut_val *arr=yyjson_mut_arr(doc);yyjson_val *x;size_t i,n;
        if(!arr)return NULL;
        yyjson_arr_foreach(v,i,n,x){
            yyjson_mut_val *item=value_copy_last(doc,x,depth+1U,cancel,held);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
        return arr;
    }
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>128U){*held=true;return NULL;}
        yyjson_mut_val *obj=yyjson_mut_obj(doc);yyjson_val *k,*x;size_t i,n;
        if(!obj)return NULL;
        yyjson_obj_foreach(v,i,n,k,x){
            yyjson_mut_val *value=value_copy_last(doc,x,depth+1U,cancel,held);
            yyjson_mut_val *key=yyjson_mut_strncpy(doc,yyjson_get_str(k),yyjson_get_len(k));
            if(!value||!key||!yyjson_mut_obj_put(obj,key,value))return NULL;
        }
        return obj;
    }
    return yyjson_val_mut_copy(doc,v);
}
int vr_knowledge_import_parse_batch(const char *boundary,const char *body,size_t length,
    const atomic_bool *cancelled,vr_knowledge_import_batch *out,const char **detail){
    if(!out||out->rows||out->format||!detail)return 500;
    *detail=KNOWLEDGE_IMPORT_NO_EFFECT;
    if(!alive(cancelled))return 503;
    if(length>VR_KNOWLEDGE_IMPORT_BODY_MAX){*detail="payload too large: knowledge import request exceeds bounded limit";return 413;}
    form f={.format="auto",.format_len=4U,.lang="zh",.lang_len=2U,.cancelled=cancelled};
    int status=vr_multipart_visit_fields(boundary,body,length,VR_KNOWLEDGE_IMPORT_BODY_MAX,cancelled,field,&f);
    if(status!=200){*detail=f.detail?f.detail:"invalid input: invalid knowledge import multipart";return status;}
    if(!f.file_present){*detail="invalid input: knowledge import file missing";return 400;}
    const char *format=format_resolve(&f);
    if(!format){*detail="invalid input: knowledge import format must be csv, json, or srt";return 400;}
    const char *data=f.file;size_t n=f.file_len;
    if(n>=3U&&!memcmp(data,"\xef\xbb\xbf",3U)){data+=3U;n-=3U;}
    if(!utf8(data,n)){*detail="invalid input: knowledge import file must be UTF-8";return 400;}
    yyjson_doc *doc=NULL,*result=NULL;yyjson_mut_doc *filtered=NULL;char *raw=NULL;
    if(!strcmp(format,"json")){
        doc=yyjson_read(data,n,0U);
        if(!doc){*detail="invalid input: invalid knowledge import JSON";return 400;}
        yyjson_val *root=yyjson_doc_get_root(doc),*entries=root,*k,*v;size_t i,count;
        bool uncertain=false;
        status=501;
        if(!value_depth(root,0U,cancelled,&uncertain)||uncertain||
            yyjson_doc_get_val_count(doc)>KNOWLEDGE_IMPORT_SHAPE_MAX)goto done;
        if(yyjson_is_obj(root))yyjson_obj_foreach(root,i,count,k,v)if(key_is(k,"items"))entries=v;
        if(!yyjson_is_arr(entries)){*detail="invalid input: JSON import must be an array or object with items array";status=400;goto done;}
        filtered=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=filtered?yyjson_mut_arr(filtered):NULL;
        if(!arr){status=500;goto done;}
        yyjson_mut_doc_set_root(filtered,arr);size_t rows=0;
        yyjson_arr_foreach(entries,i,count,v){
            if(!yyjson_is_obj(v))continue;
            if(++rows>KNOWLEDGE_IMPORT_ROWS){*detail="invalid input: knowledge import contains more than 2000 items";status=400;goto done;}
            bool held=false;
            yyjson_mut_val *copy=value_copy_last(filtered,v,0U,cancelled,&held);
            if(!copy){status=held?501:500;goto done;}
            if(!yyjson_mut_arr_append(arr,copy)){status=500;goto done;}
        }
        size_t bytes=0;raw=yyjson_mut_write(filtered,0U,&bytes);
        if(!raw){status=500;goto done;}
        if(bytes>32U*1024U*1024U)goto done;
        result=yyjson_read(raw,bytes,0U);if(!result){status=500;goto done;}
    }else{
        size_t count=0;status=vr_knowledge_import_rows(format,f.filename,f.file,f.file_len,
            f.lang,f.lang_len,f.domain,f.domain_len,cancelled,&raw,&count,detail);
        if(status!=200)goto done;
        if(!raw||strnlen(raw,32U*1024U*1024U+1U)>32U*1024U*1024U){status=501;goto done;}
        result=yyjson_read(raw,strlen(raw),0U);
        if(!result||!yyjson_is_arr(yyjson_doc_get_root(result))||
           yyjson_arr_size(yyjson_doc_get_root(result))!=count||
           yyjson_doc_get_val_count(result)>KNOWLEDGE_IMPORT_SHAPE_MAX){status=501;goto done;}
    }
    if(!alive(cancelled)){status=503;goto done;}
    out->rows=result;result=NULL;out->format=format;
    memcpy(out->lang,f.lang,sizeof(out->lang));out->lang_len=f.lang_len;
    memcpy(out->domain,f.domain,sizeof(out->domain));out->domain_len=f.domain_len;
    *detail=NULL;status=200;
done:
    free(raw);yyjson_mut_doc_free(filtered);yyjson_doc_free(doc);yyjson_doc_free(result);
    if(!alive(cancelled)){vr_knowledge_import_batch_clear(out);*detail="knowledge import interrupted";return 503;}
    return status;
}
