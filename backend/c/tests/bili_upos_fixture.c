#include "videoroll/bili_upos_core.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t u(yyjson_val *v,const char *k){return yyjson_get_uint(yyjson_obj_get(v,k));}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;
    int status;bool ok=true;
    if(op&&!strcmp(op,"complete")){
        yyjson_val *a=yyjson_obj_get(v,"records");size_t count=yyjson_arr_size(a);
        vr_bili_upos_completion *rec=count<=25000&&count?calloc(count,sizeof(*rec)):NULL;
        if(count&&count<=25000&&!rec)return NULL;
        yyjson_val *item;size_t i,n;
        if(rec)yyjson_arr_foreach(a,i,n,item)rec[i]=(vr_bili_upos_completion){u(item,"number"),u(item,"length"),u(item,"label")};
        status=vr_bili_upos_numeric_completions(u(v,"size"),u(v,"chunks"),rec,count,&detail);
        if(status==200){
            yyjson_mut_val *parts=yyjson_mut_arr(d);ok=parts&&yyjson_mut_obj_add_val(d,o,"parts",parts);
            for(i=0;ok&&i<count;i++){
                yyjson_mut_val *p=yyjson_mut_obj(d);
                ok=p&&yyjson_mut_obj_add_uint(d,p,"number",rec[i].number)&&
                    yyjson_mut_obj_add_uint(d,p,"label",rec[i].label)&&yyjson_mut_arr_append(parts,p);
            }
        }
        free(rec);
    }else{
        vr_bili_upos_plan p;
        status=vr_bili_upos_numeric_plan(u(v,"size"),u(v,"chunk_size"),u(v,"requested"),u(v,"idx"),&p,&detail);
        if(status==200){
            yyjson_mut_val *q=yyjson_mut_obj(d);
            ok=q&&yyjson_mut_obj_add_val(d,o,"plan",q)&&yyjson_mut_obj_add_uint(d,q,"chunks",p.chunks)&&
                yyjson_mut_obj_add_uint(d,q,"workers",p.workers)&&yyjson_mut_obj_add_uint(d,q,"part_number",p.part_number)&&
                yyjson_mut_obj_add_uint(d,q,"chunk",p.chunk)&&yyjson_mut_obj_add_uint(d,q,"start",p.start)&&
                yyjson_mut_obj_add_uint(d,q,"size",p.size)&&yyjson_mut_obj_add_uint(d,q,"end",p.end)&&
                yyjson_mut_obj_add_uint(d,q,"total",p.total);
        }
    }
    ok=ok&&yyjson_mut_obj_add_int(d,o,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,o,"detail",detail);
    return ok?o:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *p=malloc(cap+1U);if(!p)return 2;
    size_t bytes=fread(p,1,cap+1U,stdin);yyjson_doc *in=bytes<=cap?yyjson_read(p,bytes,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!arr){yyjson_mut_doc_free(d);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(d,arr);yyjson_val *v;size_t i,n;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v)if(!yyjson_mut_arr_append(arr,run(d,v))){ok=false;break;}
    p=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
