#include "videoroll/translation_glossary.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool from_json(yyjson_val *array,vr_translation_rows *rows){
    if(!yyjson_is_arr(array)||yyjson_arr_size(array)>1024U)return false;
    rows->count=yyjson_arr_size(array);
    rows->rows=calloc(rows->count?rows->count:1U,sizeof(*rows->rows));
    if(!rows->rows){rows->count=0;return false;}
    size_t i,n;yyjson_val *item;
    yyjson_arr_foreach(array,i,n,item){
        const char *s=yyjson_get_str(item);size_t len=yyjson_get_len(item);
        if(!s){vr_translation_rows_clear(rows);return false;}
        rows->rows[i].text=malloc(len+1U);
        if(!rows->rows[i].text){vr_translation_rows_clear(rows);return false;}
        memcpy(rows->rows[i].text,s,len);rows->rows[i].text[len]=0;rows->rows[i].length=len;
    }
    return true;
}
static yyjson_mut_val *run(yyjson_mut_doc *doc,yyjson_val *input){
    yyjson_mut_val *result=yyjson_mut_obj(doc);
    yyjson_mut_doc *value=NULL;vr_error e;vr_error_clear(&e);
    const char *mode=yyjson_get_str(yyjson_obj_get(input,"mode"));bool ok=false,found=false;
    yyjson_val *g=yyjson_obj_get(input,"glossary");
    if(!strcmp(mode,"validate"))ok=vr_translation_glossary_validate(g,&e);
    else if(!strcmp(mode,"contains")){
        yyjson_val *t=yyjson_obj_get(input,"term");
        ok=vr_translation_glossary_contains(g,yyjson_get_str(t),yyjson_get_len(t),&found,&e);
        if(ok)yyjson_mut_obj_add_bool(doc,result,"value",found);
    }else if(!strcmp(mode,"mentions")){
        yyjson_val *s=yyjson_obj_get(input,"source"),*n=yyjson_obj_get(input,"needle");
        ok=vr_translation_mentions(yyjson_get_str(s),yyjson_get_len(s),yyjson_get_str(n),yyjson_get_len(n),&found,&e);
        if(ok)yyjson_mut_obj_add_bool(doc,result,"value",found);
    }else if(!strcmp(mode,"protect")){
        yyjson_val *raw=yyjson_obj_get(input,"memory_raw");
        ok=vr_translation_protect_glossary(yyjson_get_str(raw),yyjson_get_len(raw),g,&value,&e);
    }else{
        vr_translation_rows batch={0};
        if(from_json(yyjson_obj_get(input,"batch"),&batch))
            ok=vr_translation_constraints(&batch,g,yyjson_obj_get(input,"memory"),&value,&e);
        vr_translation_rows_clear(&batch);
    }
    yyjson_mut_obj_add_bool(doc,result,"ok",ok);
    if(ok&&value)yyjson_mut_obj_add_val(doc,result,"value",yyjson_mut_val_mut_copy(doc,yyjson_mut_doc_get_root(value)));
    if(!ok)yyjson_mut_obj_add_strcpy(doc,result,"error",e.message);
    yyjson_mut_doc_free(value);return result;
}
int main(void){
    const size_t cap=32U*1024U*1024U;
    char *input=malloc(cap+1U);if(!input)return 2;
    size_t n=fread(input,1,cap+1U,stdin);if(n>cap){free(input);return 2;}
    yyjson_doc *source=yyjson_read(input,n,0);free(input);if(!source)return 2;
    yyjson_mut_doc *dest=yyjson_mut_doc_new(NULL);yyjson_mut_val *array=yyjson_mut_arr(dest);yyjson_mut_doc_set_root(dest,array);
    size_t i,m;yyjson_val *item;
    yyjson_arr_foreach(yyjson_doc_get_root(source),i,m,item)yyjson_mut_arr_append(array,run(dest,item));
    char *json=yyjson_mut_write(dest,0,NULL);yyjson_mut_doc_free(dest);yyjson_doc_free(source);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
