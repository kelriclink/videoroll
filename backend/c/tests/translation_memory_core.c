#include "videoroll/translation_memory.h"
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
    const char *mode=yyjson_get_str(yyjson_obj_get(input,"mode"));bool ok=false;
    if(mode&&!strcmp(mode,"summary")){
        char *summary=NULL;size_t n=0;
        ok=vr_translation_running_summary(yyjson_obj_get(input,"response"),yyjson_get_bool(yyjson_obj_get(input,"enabled")),
            yyjson_get_bool(yyjson_obj_get(input,"eligible")),&summary,&n,&e);
        if(ok)yyjson_mut_obj_add_val(doc,result,"value",yyjson_mut_strncpy(doc,summary,n));
        free(summary);
    }else{
        vr_translation_rows batch={0};
        yyjson_val *base=yyjson_obj_get(input,"base"),*update=yyjson_obj_get(input,"update");
        if(from_json(yyjson_obj_get(input,"batch"),&batch))
            ok=vr_translation_memory_merge(yyjson_get_str(base),yyjson_get_len(base),yyjson_get_str(update),yyjson_get_len(update),
                &batch,yyjson_get_uint(yyjson_obj_get(input,"scene")),yyjson_get_bool(yyjson_obj_get(input,"parallel")),&value,&e);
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
