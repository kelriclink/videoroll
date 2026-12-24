#include "videoroll/whisper_upload_wire.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define LINE_CAP (4U*1024U*1024U)
static vr_upload_text text(yyjson_val *o,const char *key){
    yyjson_val *v=yyjson_obj_get(o,key);
    return (vr_upload_text){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};
}
static bool flag(yyjson_val *o,const char *key){return yyjson_get_bool(yyjson_obj_get(o,key));}
static void result(vr_upload_wire_result r){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);assert(d);
    yyjson_mut_val *o=yyjson_mut_obj(d);assert(o);yyjson_mut_doc_set_root(d,o);
    assert(yyjson_mut_obj_add_bool(d,o,"ready",r.ready));
    assert(yyjson_mut_obj_add_uint(d,o,"status",r.status));
    assert(yyjson_mut_obj_add_str(d,o,"detail",r.detail));
    assert(yyjson_mut_obj_add_strcpy(d,o,"name",r.name));
    assert(yyjson_mut_obj_add_uint(d,o,"completed_bytes",r.completed_bytes));
    assert(yyjson_mut_obj_add_uint(d,o,"completed_writes",r.completed_writes));
    assert(yyjson_mut_obj_add_uint(d,o,"attempts",r.attempts));
    char *s=yyjson_mut_write(d,0,NULL);assert(s);puts(s);free(s);yyjson_mut_doc_free(d);
}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');
        yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d),*a=yyjson_obj_get(o,"chunks");assert(yyjson_is_arr(a));
        size_t count=yyjson_arr_size(a);vr_upload_chunk *chunks=NULL;
        if(count<=65536U){chunks=calloc(count?count:1U,sizeof(*chunks));assert(chunks);}
        for(size_t i=0;chunks&&i<count;i++){
            yyjson_val *x=yyjson_arr_get(a,i);
            chunks[i]=(vr_upload_chunk){flag(x,"malformed"),yyjson_get_uint(yyjson_obj_get(x,"size")),flag(x,"write_ok")};
        }
        vr_upload_wire_input in={.name=text(o,"name"),.gate=text(o,"gate"),.field_name=text(o,"field_name"),
            .filename=text(o,"filename"),.first=(vr_upload_first)yyjson_get_int(yyjson_obj_get(o,"first")),
            .root_ok=flag(o,"root_ok"),.dest_probe_ok=flag(o,"dest_probe_ok"),.dest_exists=flag(o,"dest_exists"),
            .temp_open_ok=flag(o,"temp_open_ok"),.chunks=chunks,.chunk_count=count,
            .flush_ok=flag(o,"flush_ok"),.sync_ok=flag(o,"sync_ok")};
        result(vr_whisper_upload_wire(&in));free(chunks);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
