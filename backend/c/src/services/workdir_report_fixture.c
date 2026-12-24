#include "videoroll/workdir_report_fixture.h"

#include <stdbool.h>
#include <stdlib.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define OBSERVATION_MAX 50U
#define ERROR_MAX 1024U
#define TEXT_MAX 65536U
#define TEXT_TOTAL_MAX (2U*1024U*1024U)

static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
static bool valid_text(vr_workdir_report_text t){
    if(!t.data||t.length>TEXT_MAX)return false;
    for(int32_t i=0;i<(int32_t)t.length;){
        UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);
        if(c<0)return false;
    }
    return true;
}
static uint64_t saturating_add(uint64_t a,uint64_t b){return b>UINT64_MAX-a?UINT64_MAX:a+b;}
int vr_workdir_report_overlay(const vr_workdir_report_after *after,
    const vr_workdir_report_observation *observations,size_t count,
    const vr_workdir_report_text *errors,size_t error_count,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(!after||count>OBSERVATION_MAX||error_count>ERROR_MAX||(count&&!observations)||(error_count&&!errors))
        return fail(detail,501,"synthetic workdir report outside qualified bounds");
    size_t total=0;
    for(size_t i=0;i<count;++i){
        vr_workdir_report_text t=observations[i].marker;
        if(!valid_text(t)||!t.length||t.length>TEXT_TOTAL_MAX-total)
            return fail(detail,501,"synthetic display marker outside qualified bounds");
        total+=t.length;
    }
    for(size_t i=0;i<error_count;++i){
        vr_workdir_report_text t=errors[i];
        if(!valid_text(t)||t.length>TEXT_TOTAL_MAX-total)
            return fail(detail,501,"synthetic error marker outside qualified bounds");
        total+=t.length;
    }
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    yyjson_mut_val *paths=doc?yyjson_mut_arr(doc):NULL;
    yyjson_mut_val *errs=doc?yyjson_mut_arr(doc):NULL;
    if(!root||!paths||!errs)goto oom;
    size_t deleted_dirs=0;uint64_t deleted_bytes=0;
    /* Original arithmetic on already supplied completed hypothetical
     * observations. No path interpretation or decision occurs here. */
    for(size_t i=0;i<count;++i){
        ++deleted_dirs;
        deleted_bytes=saturating_add(deleted_bytes,observations[i].size_bytes);
        vr_workdir_report_text t=observations[i].marker;
        yyjson_mut_val *v=yyjson_mut_strncpy(doc,t.data,t.length);
        if(!v||!yyjson_mut_arr_append(paths,v))goto oom;
    }
    for(size_t i=0;i<error_count;++i){
        vr_workdir_report_text t=errors[i];
        yyjson_mut_val *v=yyjson_mut_strncpy(doc,t.data,t.length);
        if(!v||!yyjson_mut_arr_append(errs,v))goto oom;
    }
    /* Retain just the four after numeric fields in the qualified scope.
     * The four final overlay keys are freshly generated, not stale counters. */
    if(!yyjson_mut_obj_add_uint(doc,root,"scanned_dirs",after->scanned_dirs)||
       !yyjson_mut_obj_add_uint(doc,root,"reclaimable_dirs",after->reclaimable_dirs)||
       !yyjson_mut_obj_add_uint(doc,root,"total_bytes",after->total_bytes)||
       !yyjson_mut_obj_add_uint(doc,root,"reclaimable_bytes",after->reclaimable_bytes)||
       !yyjson_mut_obj_add_uint(doc,root,"deleted_dirs",(uint64_t)deleted_dirs)||
       !yyjson_mut_obj_add_uint(doc,root,"deleted_bytes",deleted_bytes)||
       !yyjson_mut_obj_add_val(doc,root,"deleted_paths",paths)||
       !yyjson_mut_obj_add_val(doc,root,"errors",errs))goto oom;
    yyjson_mut_doc_set_root(doc,root);*json=yyjson_mut_write(doc,0,NULL);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic workdir report display unavailable");
    return 200;
oom:
    yyjson_mut_doc_free(doc);
    return fail(detail,500,"synthetic workdir report display unavailable");
}
