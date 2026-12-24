#define _POSIX_C_SOURCE 200809L
#include "videoroll/stitch_count_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool number(yyjson_val *v,uint32_t *n){
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>UINT32_MAX)return false;
    *n=(uint32_t)yyjson_get_uint(v);return true;
}
static bool parse(yyjson_val *v,vr_stitch_marker *rows,size_t *count){
    if(!yyjson_is_arr(v)||yyjson_arr_size(v)>VR_STITCH_FIXTURE_MAX)return false;
    *count=yyjson_arr_size(v);
    for(size_t i=0;i<*count;i++){
        yyjson_val *row=yyjson_arr_get(v,i);uint32_t m;
        if(yyjson_arr_size(row)!=3U||!number(yyjson_arr_get(row,0),&rows[i].start_ms)||
           !number(yyjson_arr_get(row,1),&rows[i].end_ms)||!number(yyjson_arr_get(row,2),&m))return false;
        rows[i].marker=(unsigned)m;
    }
    return true;
}
static bool lit(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static yyjson_mut_doc *process(yyjson_val *v){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_mut_doc_set_root(d,o);
    bool ok=false;
    if(lit(yyjson_obj_get(v,"fixture"),"stitch-fictional-1")){
        yyjson_val *mode=yyjson_obj_get(v,"mode");
        if(lit(mode,"class")&&yyjson_obj_size(v)==3U){
            uint32_t m;unsigned cl;
            if(number(yyjson_obj_get(v,"marker"),&m)&&vr_stitch_marker_class((unsigned)m,&cl)){
                ok=true;yyjson_mut_obj_add_uint(d,o,"class",cl);
            }
        }else if(lit(mode,"stitch")&&yyjson_obj_size(v)==6U){
            vr_stitch_marker l[VR_STITCH_FIXTURE_MAX],r[VR_STITCH_FIXTURE_MAX];size_t nl,nr;
            uint32_t start,overlap;vr_stitch_counts c;
            if(number(yyjson_obj_get(v,"start_ms"),&start)&&number(yyjson_obj_get(v,"overlap_ms"),&overlap)&&
               parse(yyjson_obj_get(v,"left"),l,&nl)&&parse(yyjson_obj_get(v,"right"),r,&nr)&&
               vr_stitch_count_fixture(l,nl,r,nr,start,overlap,&c)){
                ok=true;yyjson_mut_obj_add_bool(d,o,"accepted",c.accepted);
                yyjson_mut_obj_add_uint(d,o,"left_keep",c.left_keep);yyjson_mut_obj_add_uint(d,o,"right_skip",c.right_skip);
            }
        }
    }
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
