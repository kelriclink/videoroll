#define _POSIX_C_SOURCE 200809L
#include "videoroll/asr_geometry_fixture.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool uintv(yyjson_val *v,uint64_t *n){
    if(!yyjson_is_uint(v))return false;
    *n=yyjson_get_uint(v);return true;
}
static bool small(yyjson_val *v,unsigned *n){
    uint64_t x;if(!uintv(v,&x)||x>UINT32_MAX)return false;*n=(unsigned)x;return true;
}
static bool sint(yyjson_val *v,int64_t *n){
    if(yyjson_is_sint(v)){*n=yyjson_get_sint(v);return true;}
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>INT64_MAX)return false;
    *n=(int64_t)yyjson_get_uint(v);return true;
}
static bool boolean(yyjson_val *v,bool *b){
    if(!yyjson_is_bool(v))return false;
    *b=yyjson_get_bool(v);return true;
}
static bool literal(yyjson_val *v,const char *x){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(x)&&!memcmp(yyjson_get_str(v),x,strlen(x));
}
static yyjson_mut_val *bits(yyjson_mut_doc *d,double x){
    uint64_t u;memcpy(&u,&x,sizeof(u));char buf[17];snprintf(buf,sizeof(buf),"%016" PRIx64,u);
    return yyjson_mut_strcpy(d,buf);
}
static bool geometry(yyjson_mut_doc *d,yyjson_mut_val *o,yyjson_val *v){
    int64_t ms;vr_asr_virtual_flags f;yyjson_val *a=yyjson_obj_get(v,"flags"),*indices=yyjson_obj_get(v,"indices");
    if(yyjson_obj_size(v)!=5U||!sint(yyjson_obj_get(v,"duration_ms"),&ms)||
       yyjson_arr_size(a)!=4U||!boolean(yyjson_arr_get(a,0),&f.local)||!boolean(yyjson_arr_get(a,1),&f.cloudflare)||
       !boolean(yyjson_arr_get(a,2),&f.groq)||!boolean(yyjson_arr_get(a,3),&f.external_options)||
       !yyjson_is_arr(indices)||yyjson_arr_size(indices)>64U)return false;
    size_t n=yyjson_arr_size(indices);uint64_t idx[64];
    for(size_t i=0;i<n;i++)if(!uintv(yyjson_arr_get(indices,i),&idx[i])||idx[i]>100000U)return false;
    vr_asr_virtual_geometry g;
    if(!vr_asr_geometry_fixture(ms,f,&g)){
        yyjson_mut_obj_add_str(d,o,"error","ASR duration is invalid or exceeds 48 hours");return true;
    }
    yyjson_mut_obj_add_val(d,o,"window",bits(d,g.window));yyjson_mut_obj_add_val(d,o,"overlap",bits(d,g.overlap));
    yyjson_mut_obj_add_val(d,o,"stride",bits(d,g.stride));yyjson_mut_obj_add_uint(d,o,"count",g.count);
    yyjson_mut_obj_add_bool(d,o,"direct",g.direct);yyjson_mut_obj_add_bool(d,o,"wav",g.wav);
    yyjson_mut_val *rows=yyjson_mut_arr(d);yyjson_mut_obj_add_val(d,o,"slots",rows);
    for(size_t i=0;i<n;i++){
        vr_asr_virtual_slot s;
        if(!vr_asr_geometry_slot(&g,(size_t)idx[i],&s)){yyjson_mut_arr_append(rows,yyjson_mut_null(d));continue;}
        yyjson_mut_val *row=yyjson_mut_arr(d);yyjson_mut_arr_append(rows,row);
        yyjson_mut_arr_append(row,bits(d,s.start));yyjson_mut_arr_append(row,bits(d,s.seconds));
        yyjson_mut_arr_append(row,yyjson_mut_uint(d,s.offset_ms));
    }
    return true;
}
static bool identity(yyjson_mut_doc *d,yyjson_mut_val *o,yyjson_val *v){
    unsigned sh,p,m;
    if(yyjson_obj_size(v)!=4U||!small(yyjson_obj_get(v,"shape"),&sh)||!small(yyjson_obj_get(v,"presence"),&p)||
       !vr_asr_identity_fixture(sh,p,&m))return false;
    yyjson_mut_obj_add_uint(d,o,"presence",m);return true;
}
static bool equality(yyjson_mut_doc *d,yyjson_mut_val *o,yyjson_val *v){
    unsigned rev,m,s,l,result;uint64_t off,expected;
    if(yyjson_obj_size(v)!=8U||!small(yyjson_obj_get(v,"revision"),&rev)||!uintv(yyjson_obj_get(v,"cached_offset"),&off)||
       !uintv(yyjson_obj_get(v,"offset"),&expected)||!small(yyjson_obj_get(v,"marker"),&m)||
       !small(yyjson_obj_get(v,"semantic"),&s)||!small(yyjson_obj_get(v,"legacy"),&l)||
       !vr_asr_equality_fixture(rev,off,expected,m,s,l,&result))return false;
    yyjson_mut_obj_add_uint(d,o,"match",result);return true;
}
static yyjson_mut_doc *process(yyjson_val *v){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_mut_doc_set_root(d,o);
    bool ok=false;yyjson_val *mode=yyjson_obj_get(v,"mode");
    if(literal(yyjson_obj_get(v,"fixture"),"asr-fictional-1")){
        if(literal(mode,"geometry"))ok=geometry(d,o,v);
        else if(literal(mode,"identity"))ok=identity(d,o,v);
        else if(literal(mode,"equality"))ok=equality(d,o,v);
    }
    yyjson_mut_obj_add_bool(d,o,"ok",ok);return d;
}
int main(void){
    char *line=NULL;size_t capacity=0;ssize_t len;
    while((len=getline(&line,&capacity,stdin))>=0){
        yyjson_doc *in=(size_t)len<=32768U?yyjson_read(line,(size_t)len,0):NULL;
        yyjson_mut_doc *out=in?process(yyjson_doc_get_root(in)):NULL;
        char *s=out?yyjson_mut_write(out,0,NULL):NULL;
        puts(s?s:"{\"ok\":false}");free(s);if(out)yyjson_mut_doc_free(out);if(in)yyjson_doc_free(in);
    }
    free(line);return ferror(stdin)||ferror(stdout)?1:0;
}
