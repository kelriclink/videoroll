#include "videoroll/translation_batch.h"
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
static yyjson_mut_val *rows_json(yyjson_mut_doc *d,const vr_translation_rows *rows){
    yyjson_mut_val *array=yyjson_mut_arr(d);
    for(size_t i=0;i<rows->count;i++){
        const vr_translation_row *r=&rows->rows[i];
        yyjson_mut_arr_append(array,yyjson_mut_strncpy(d,r->text?r->text:"",r->length));
    }
    return array;
}
static yyjson_mut_val *range_json(yyjson_mut_doc *d,vr_translation_range r){
    yyjson_mut_val *a=yyjson_mut_arr(d);
    yyjson_mut_arr_append(a,yyjson_mut_uint(d,r.start));yyjson_mut_arr_append(a,yyjson_mut_uint(d,r.end));return a;
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *item){
    yyjson_mut_val *out=yyjson_mut_obj(d);
    const char *mode=yyjson_get_str(yyjson_obj_get(item,"mode"));
    yyjson_val *content=yyjson_obj_get(item,"content");
    vr_translation_rows rows={0},draft={0};
    vr_error e;vr_error_clear(&e);bool ok=false;
    if(!strcmp(mode,"parse")){
        yyjson_doc *parsed=NULL;
        ok=vr_translation_parse(yyjson_get_str(content),yyjson_get_len(content),
            (size_t)yyjson_get_uint(yyjson_obj_get(item,"count")),&rows,&parsed,&e);
        if(ok){
            yyjson_mut_obj_add_val(d,out,"rows",rows_json(d,&rows));
            yyjson_mut_obj_add_val(d,out,"parsed",yyjson_val_mut_copy(d,yyjson_doc_get_root(parsed)));
            yyjson_mut_obj_add_bool(d,out,"context_eligible",vr_translation_context_eligible(&rows));
        }
        yyjson_doc_free(parsed);
    }else if(!strcmp(mode,"repair")){
        if(!from_json(yyjson_obj_get(item,"draft"),&draft))goto done;
        ok=vr_translation_repair(yyjson_get_str(content),yyjson_get_len(content),&draft,yyjson_obj_get(item,"issues"),&rows,&e);
        if(ok)yyjson_mut_obj_add_val(d,out,"rows",rows_json(d,&rows));
    }else if(!strcmp(mode,"missing")){
        if(!from_json(yyjson_obj_get(item,"rows"),&rows))goto done;
        vr_translation_range *runs=NULL;size_t count=0;
        ok=vr_translation_missing_runs(&rows,(size_t)yyjson_get_uint(yyjson_obj_get(item,"start")),
                                        (size_t)yyjson_get_uint(yyjson_obj_get(item,"end")),&runs,&count,&e);
        if(ok){
            yyjson_mut_val *a=yyjson_mut_arr(d);
            for(size_t i=0;i<count;i++)yyjson_mut_arr_append(a,range_json(d,runs[i]));
            yyjson_mut_obj_add_val(d,out,"runs",a);
        }
        free(runs);
    }else if(!strcmp(mode,"plan")){
        if(!from_json(yyjson_obj_get(item,"rows"),&rows))goto done;
        vr_translation_adaptive *p=NULL;
        if(!vr_translation_adaptive_start(&rows,(size_t)yyjson_get_uint(yyjson_obj_get(item,"width")),
             yyjson_get_bool(yyjson_obj_get(item,"shrink")),&p,&e))goto done;
        yyjson_mut_val *calls=yyjson_mut_arr(d);
        yyjson_val *events=yyjson_obj_get(item,"events");size_t used=0;
        for(;;){
            vr_translation_range range;
            vr_translation_plan_status state=vr_translation_adaptive_next(p,&rows,&range,&e);
            if(state==VR_TRANSLATION_PLAN_DONE){ok=true;break;}
            if(state==VR_TRANSLATION_PLAN_ERROR)break;
            yyjson_mut_arr_append(calls,range_json(d,range));
            yyjson_val *event=yyjson_arr_get(events,used++);
            if(!event){vr_error_set(&e,VR_ERROR_INTERNAL,"test event missing");break;}
            const char *s=yyjson_get_str(event);
            if(s&&!strcmp(s,"error")){
                if(!vr_translation_adaptive_after_error(p,true,&e))break;
                continue;
            }
            if(s&&!strcmp(s,"fatal")){
                if(!vr_translation_adaptive_after_error(p,false,&e))break;
                continue;
            }
            for(size_t j=range.start;j<range.end;j++){
                bool fill=s&&!strcmp(s,"fill");
                size_t k,n;yyjson_val *v;
                yyjson_arr_foreach(event,k,n,v)if(yyjson_get_uint(v)==j)fill=true;
                if(fill&&!rows.rows[j].length){
                    free(rows.rows[j].text);rows.rows[j].text=malloc(2U);
                    if(!rows.rows[j].text){vr_translation_adaptive_free(p);goto done;}
                    memcpy(rows.rows[j].text,"X",2U);rows.rows[j].length=1U;
                }
            }
            if(!vr_translation_adaptive_after_repair(p,&rows,&e))break;
        }
        yyjson_mut_obj_add_val(d,out,"calls",calls);
        yyjson_mut_obj_add_val(d,out,"rows",rows_json(d,&rows));
        yyjson_mut_obj_add_uint(d,out,"width",vr_translation_adaptive_width(p));
        vr_translation_adaptive_free(p);
    }
done:
    yyjson_mut_obj_add_bool(d,out,"ok",ok);
    if(!ok)yyjson_mut_obj_add_strcpy(d,out,"error",e.message);
    vr_translation_rows_clear(&rows);vr_translation_rows_clear(&draft);return out;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *input=malloc(cap+1U);
    if(!input)return 2;
    size_t n=fread(input,1,cap+1U,stdin);
    if(n>cap){free(input);return 2;}
    yyjson_doc *src=yyjson_read(input,n,0);free(input);
    if(!src)return 2;
    yyjson_mut_doc *dst=yyjson_mut_doc_new(NULL);yyjson_mut_val *array=yyjson_mut_arr(dst);
    yyjson_mut_doc_set_root(dst,array);
    size_t i,m;yyjson_val *item;
    yyjson_arr_foreach(yyjson_doc_get_root(src),i,m,item)yyjson_mut_arr_append(array,run(dst,item));
    char *json=yyjson_mut_write(dst,0,NULL);
    yyjson_mut_doc_free(dst);yyjson_doc_free(src);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
