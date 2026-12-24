#define _POSIX_C_SOURCE 200809L
#include "videoroll/segment_count_fixture.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool uintv(yyjson_val *v,uint32_t *n){
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>UINT32_MAX)return false;
    *n=(uint32_t)yyjson_get_uint(v);return true;
}
static bool intv(yyjson_val *v,int64_t *n){
    if(yyjson_is_sint(v)){*n=yyjson_get_sint(v);return true;}
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>INT64_MAX)return false;
    *n=(int64_t)yyjson_get_uint(v);return true;
}
static bool lit(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static yyjson_mut_val *bits(yyjson_mut_doc *d,double x){
    uint64_t u;memcpy(&u,&x,sizeof(u));char buf[17];snprintf(buf,sizeof(buf),"%016" PRIx64,u);
    return yyjson_mut_strcpy(d,buf);
}
static yyjson_mut_doc *process(yyjson_val *v){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_mut_doc_set_root(d,o);
    bool ok=false;
    yyjson_val *mode=yyjson_obj_get(v,"mode"),*markers=yyjson_obj_get(v,"markers");
    unsigned m[VR_SEGMENT_FIXTURE_LIMIT];size_t n=yyjson_arr_size(markers),count=0;
    uint32_t max;
    if(!lit(yyjson_obj_get(v,"fixture"),"segment-fictional-1")||!yyjson_is_arr(markers)||
       n>VR_SEGMENT_FIXTURE_LIMIT||!uintv(yyjson_obj_get(v,"max_chars"),&max))goto done;
    for(size_t i=0;i<n;i++){
        uint32_t x;if(!uintv(yyjson_arr_get(markers,i),&x))goto done;m[i]=(unsigned)x;
    }
    if(lit(mode,"chunks")&&yyjson_obj_size(v)==4U){
        vr_segment_count chunks[VR_SEGMENT_FIXTURE_LIMIT];
        if(!vr_segment_chunk_counts(m,n,max,chunks,&count))goto done;
        yyjson_mut_val *a=yyjson_mut_arr(d);yyjson_mut_obj_add_val(d,o,"rows",a);
        for(size_t i=0;i<count;i++){
            yyjson_mut_val *r=yyjson_mut_arr(d);yyjson_mut_arr_append(a,r);
            yyjson_mut_arr_append(r,yyjson_mut_uint(d,chunks[i].length));yyjson_mut_arr_append(r,yyjson_mut_uint(d,chunks[i].weight));
        }
        ok=true;
    }else if(lit(mode,"fallback")&&yyjson_obj_size(v)==10U){
        uint32_t sec,q;int64_t start,end,duration;yyjson_val *decoded=yyjson_obj_get(v,"decoded");
        if(!uintv(yyjson_obj_get(v,"max_seconds_ms"),&sec)||!uintv(yyjson_obj_get(v,"quality"),&q)||
           !intv(yyjson_obj_get(v,"start_ms"),&start)||!intv(yyjson_obj_get(v,"end_ms"),&end)||
           !intv(yyjson_obj_get(v,"duration_ms"),&duration)||!yyjson_is_bool(decoded))goto done;
        vr_segment_projection rows[VR_SEGMENT_FIXTURE_LIMIT];
        if(!vr_segment_fallback_counts(m,n,max,sec,start,end,duration,yyjson_get_bool(decoded),q,rows,&count))goto done;
        yyjson_mut_val *a=yyjson_mut_arr(d);yyjson_mut_obj_add_val(d,o,"rows",a);
        for(size_t i=0;i<count;i++){
            yyjson_mut_val *r=yyjson_mut_arr(d);yyjson_mut_arr_append(a,r);
            yyjson_mut_arr_append(r,yyjson_mut_uint(d,rows[i].count.length));yyjson_mut_arr_append(r,yyjson_mut_uint(d,rows[i].count.weight));
            yyjson_mut_arr_append(r,bits(d,rows[i].start));yyjson_mut_arr_append(r,bits(d,rows[i].end));
            yyjson_mut_arr_append(r,yyjson_mut_uint(d,rows[i].quality_presence));
        }
        ok=true;
    }
done:
    yyjson_mut_obj_add_bool(d,o,"ok",ok);return d;
}
int main(void){
    char *line=NULL;size_t cap=0;ssize_t len;
    while((len=getline(&line,&cap,stdin))>=0){
        yyjson_doc *in=(size_t)len<=100000U?yyjson_read(line,(size_t)len,0):NULL;
        yyjson_mut_doc *out=in?process(yyjson_doc_get_root(in)):NULL;
        char *s=out?yyjson_mut_write(out,0,NULL):NULL;
        puts(s?s:"{\"ok\":false}");free(s);if(out)yyjson_mut_doc_free(out);if(in)yyjson_doc_free(in);
    }
    free(line);return ferror(stdin)||ferror(stdout)?1:0;
}
