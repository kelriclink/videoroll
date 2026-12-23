#include "videoroll/translation_prompt.h"
#include "videoroll/translation_fit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool from_json(yyjson_val *array,vr_translation_rows *rows){
    if(!yyjson_is_arr(array)||yyjson_arr_size(array)>1024U)return false;
    rows->count=yyjson_arr_size(array);rows->rows=calloc(rows->count?rows->count:1U,sizeof(*rows->rows));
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
    yyjson_mut_doc *payload=NULL;vr_error e;vr_error_clear(&e);bool ok=false,needed=true;
    const char *mode=yyjson_get_str(yyjson_obj_get(input,"mode"));
    if(!strcmp(mode,"fit")){
        vr_translation_rows batch={0};size_t n=0;
        char *raw=yyjson_val_write(yyjson_obj_get(input,"context"),0,&n);
        if(raw&&from_json(yyjson_obj_get(input,"batch"),&batch))
            ok=vr_translation_fit_context(raw,n,&batch,yyjson_get_uint(yyjson_obj_get(input,"base")),yyjson_get_uint(yyjson_obj_get(input,"budget")),&payload,&e);
        if(ok&&payload)yyjson_mut_obj_add_val(doc,result,"value",yyjson_mut_val_mut_copy(doc,yyjson_mut_doc_get_root(payload)));
        free(raw);vr_translation_rows_clear(&batch);
    }else if(!strcmp(mode,"budget")){
        yyjson_val *output=yyjson_obj_get(input,"output");
        uint64_t budget=vr_translation_input_budget(yyjson_get_uint(yyjson_obj_get(input,"window")),yyjson_is_uint(output),yyjson_get_uint(output));
        yyjson_mut_obj_add_uint(doc,result,"value",budget);ok=true;
    }else if(!strcmp(mode,"tokens")){
        uint64_t tokens=0;ok=vr_translation_prompt_tokens(yyjson_obj_get(input,"messages"),&tokens,&e);
        if(ok)yyjson_mut_obj_add_uint(doc,result,"value",tokens);
    }else{
        yyjson_val *p=yyjson_obj_get(input,"provider"),*lang=yyjson_obj_get(input,"lang"),*style=yyjson_obj_get(input,"style");
        vr_model_provider provider={.model=(char*)yyjson_get_str(yyjson_obj_get(p,"model")),
            .api_type=(char*)yyjson_get_str(yyjson_obj_get(p,"api_type")),
            .temperature=yyjson_get_num(yyjson_obj_get(p,"temperature")),
            .max_output_tokens=yyjson_get_uint(yyjson_obj_get(p,"max_output_tokens")),
            .context_window=yyjson_get_uint(yyjson_obj_get(p,"context_window")),
            .enable_thinking=yyjson_get_bool(yyjson_obj_get(p,"enable_thinking"))};
        vr_translation_prompt_profile profile={.target_lang=yyjson_get_str(lang),.target_lang_length=yyjson_get_len(lang),
            .style=yyjson_get_str(style),.style_length=yyjson_get_len(style)};
        vr_translation_rows batch={0},draft={0};
        if(from_json(yyjson_obj_get(input,"batch"),&batch)){
            if(!strcmp(mode,"repair")){
                if(from_json(yyjson_obj_get(input,"draft"),&draft))
                    ok=vr_translation_repair_prompt(&provider,&profile,&batch,&draft,yyjson_obj_get(input,"plan"),yyjson_obj_get(input,"issues"),&needed,&payload,&e);
            }else if(!strcmp(mode,"context")){
                yyjson_val *r=yyjson_obj_get(input,"research");size_t n=0;
                char *raw=yyjson_val_write(yyjson_obj_get(input,"context"),0,&n);
                if(raw)ok=vr_translation_context_prompt(&provider,&profile,&batch,yyjson_get_str(r),yyjson_get_len(r),
                    raw,n,yyjson_get_bool(yyjson_obj_get(input,"enable_summary")),&payload,&e);
                free(raw);
            }else{
                yyjson_val *r=yyjson_obj_get(input,"research");
                ok=vr_translation_batch_prompt(&provider,&profile,&batch,yyjson_get_str(r),yyjson_get_len(r),&payload,&e);
            }
        }
        vr_translation_rows_clear(&batch);vr_translation_rows_clear(&draft);
        if(ok)yyjson_mut_obj_add_bool(doc,result,"needed",needed);
        if(ok&&payload)yyjson_mut_obj_add_val(doc,result,"value",yyjson_mut_val_mut_copy(doc,yyjson_mut_doc_get_root(payload)));
    }
    yyjson_mut_obj_add_bool(doc,result,"ok",ok);
    if(!ok)yyjson_mut_obj_add_strcpy(doc,result,"error",e.message);
    yyjson_mut_doc_free(payload);return result;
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
