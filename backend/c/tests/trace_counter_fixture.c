#define _POSIX_C_SOURCE 200809L
#include "videoroll/trace_counter_fixture.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static bool num(yyjson_val *v,uint64_t *n){
    if(!yyjson_is_uint(v))return false;
    *n=yyjson_get_uint(v);return true;
}
static bool small(yyjson_val *v,unsigned *n){
    uint64_t x;if(!num(v,&x)||x>255U)return false;*n=(unsigned)x;return true;
}
static bool boolean(yyjson_val *v,bool *b){
    if(!yyjson_is_bool(v))return false;
    *b=yyjson_get_bool(v);return true;
}
static bool marker(yyjson_val *v,vr_trace_marker *m){
    uint64_t n;
    if(yyjson_arr_size(v)!=2U||!small(yyjson_arr_get(v,0),&m->kind)||
       !num(yyjson_arr_get(v,1),&n)||n>VR_TRACE_FIXTURE_MAX_MARKERS)return false;
    m->count=(size_t)n;return true;
}
static bool choice(yyjson_val *v,vr_trace_choice *c){
    return yyjson_arr_size(v)==4U&&small(yyjson_arr_get(v,0),&c->shape)&&
        marker(yyjson_arr_get(v,1),&c->content)&&marker(yyjson_arr_get(v,2),&c->primary)&&marker(yyjson_arr_get(v,3),&c->fallback);
}
static bool event(yyjson_val *v,vr_trace_marker_event *e){
    return yyjson_arr_size(v)==7U&&small(yyjson_arr_get(v,0),&e->line)&&
        num(yyjson_arr_get(v,1),&e->now_ms)&&boolean(yyjson_arr_get(v,2),&e->flush_ok)&&
        boolean(yyjson_arr_get(v,3),&e->error_nonnull)&&small(yyjson_arr_get(v,4),&e->choices)&&
        choice(yyjson_arr_get(v,5),&e->delta)&&choice(yyjson_arr_get(v,6),&e->message);
}
static yyjson_mut_doc *process(yyjson_val *v){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_mut_doc_set_root(d,o);
    bool agent=false,ok=false;
    vr_trace_marker_event events[VR_TRACE_FIXTURE_MAX_EVENTS]={0};
    vr_trace_counter_snapshot snapshots[VR_TRACE_FIXTURE_MAX_EVENTS]={0};
    yyjson_val *a=yyjson_obj_get(v,"events"),*f=yyjson_obj_get(v,"fixture");
    size_t n=yyjson_arr_size(a);
    if(yyjson_obj_size(v)==3U&&yyjson_is_str(f)&&yyjson_get_len(f)==17U&&
       memcmp(yyjson_get_str(f),"trace-fictional-1",17U)==0&&
       boolean(yyjson_obj_get(v,"agent"),&agent)&&yyjson_is_arr(a)&&n<=VR_TRACE_FIXTURE_MAX_EVENTS){
        ok=true;for(size_t i=0;i<n;i++)if(!event(yyjson_arr_get(a,i),&events[i])){ok=false;break;}
        if(ok)ok=vr_trace_count_fixture(agent,events,n,snapshots);
    }
    yyjson_mut_obj_add_bool(d,o,"ok",ok);
    if(ok){
        yyjson_mut_val *rows=yyjson_mut_arr(d);yyjson_mut_obj_add_val(d,o,"snapshots",rows);
        for(size_t i=0;i<n;i++){
            vr_trace_counter_snapshot s=snapshots[i];yyjson_mut_val *r=yyjson_mut_arr(d);yyjson_mut_arr_append(rows,r);
            yyjson_mut_arr_append(r,yyjson_mut_uint(d,s.seen));yyjson_mut_arr_append(r,yyjson_mut_uint(d,s.saved));
            yyjson_mut_arr_append(r,yyjson_mut_uint(d,s.pending_chars));yyjson_mut_arr_append(r,yyjson_mut_uint(d,s.pending_bytes));
            yyjson_mut_arr_append(r,yyjson_mut_bool(d,s.truncated));yyjson_mut_arr_append(r,yyjson_mut_bool(d,s.done));
            yyjson_mut_arr_append(r,yyjson_mut_bool(d,s.flushed));
        }
    }
    return d;
}
int main(void){
    char *line=NULL;size_t cap=0;ssize_t len;
    while((len=getline(&line,&cap,stdin))>=0){
        yyjson_doc *in=(size_t)len<=1000000U?yyjson_read(line,(size_t)len,0):NULL;
        yyjson_mut_doc *out=in?process(yyjson_doc_get_root(in)):NULL;
        char *encoded=out?yyjson_mut_write(out,0,NULL):NULL;
        puts(encoded?encoded:"{\"ok\":false}");
        free(encoded);if(out)yyjson_mut_doc_free(out);if(in)yyjson_doc_free(in);
    }
    free(line);return ferror(stdin)||ferror(stdout)?1:0;
}
