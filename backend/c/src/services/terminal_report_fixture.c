#include "videoroll/terminal_report_fixture.h"

#include <stdbool.h>
#include <stdlib.h>
#include <yyjson.h>

#define ROW_MAX 32U

typedef struct {
    int64_t matched_tasks,matched_assets,matched_subtitles,deleted_assets,deleted_subtitles;
    int64_t deleted_objects,pending_objects,native_deleted_objects;
    uint64_t deleted_bytes;
} summary;

static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
static bool add_count(int64_t *total,int64_t n){
    if(n<0||*total<0||n>INT64_MAX-*total)return false;
    *total+=n;return true;
}
static uint64_t saturating_add(uint64_t a,uint64_t b){
    return b>UINT64_MAX-a?UINT64_MAX:a+b;
}
int vr_terminal_report_project(const vr_terminal_report_shared_row *shared,size_t shared_count,
    const vr_terminal_report_native_row *native,size_t native_count,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(shared_count>ROW_MAX||native_count>ROW_MAX||(shared_count&&!shared)||(native_count&&!native))
        return fail(detail,501,"synthetic report row count outside qualified bounds");
    summary s={0};
    for(size_t i=0;i<shared_count;++i){
        const vr_terminal_report_shared_row *r=&shared[i];
        int64_t assets=0,subs=0;
        /* Exactly preserve original grouping: deleted_assets+native_assets,
         * then accumulate; same for subtitles. Checked bounds are a hold,
         * not a different saturating policy for signed report counters. */
        if(!add_count(&assets,r->deleted_assets)||!add_count(&assets,r->native_assets)||
           !add_count(&subs,r->deleted_subs)||!add_count(&subs,r->native_subtitles)||
           !add_count(&s.matched_tasks,1)||!add_count(&s.matched_assets,r->assets_len)||
           !add_count(&s.matched_subtitles,r->subtitles_len)||!add_count(&s.deleted_assets,assets)||
           !add_count(&s.deleted_subtitles,subs)||!add_count(&s.deleted_objects,r->task_deleted)||
           !add_count(&s.native_deleted_objects,r->native_count)||!add_count(&s.pending_objects,r->task_pending))
            return fail(detail,501,"synthetic report counter outside qualified signed bounds");
        s.deleted_bytes=saturating_add(s.deleted_bytes,r->task_bytes);
    }
    int64_t tasks=0;uint64_t dirs=0,bytes=0;
    /* Only supplied numeric observations. No test or choice of whether
     * anything should be deleted occurs in this function. */
    for(size_t i=0;i<native_count;++i){
        ++tasks;
        dirs=saturating_add(dirs,native[i].removed);
        bytes=saturating_add(bytes,native[i].released);
    }
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o=doc?yyjson_mut_obj(doc):NULL;
    bool ok=o&&yyjson_mut_obj_add_int(doc,o,"matched_tasks",s.matched_tasks)&&
        yyjson_mut_obj_add_int(doc,o,"matched_assets",s.matched_assets)&&
        yyjson_mut_obj_add_int(doc,o,"matched_subtitles",s.matched_subtitles)&&
        yyjson_mut_obj_add_int(doc,o,"deleted_assets",s.deleted_assets)&&
        yyjson_mut_obj_add_int(doc,o,"deleted_subtitles",s.deleted_subtitles)&&
        yyjson_mut_obj_add_int(doc,o,"deleted_objects",s.deleted_objects)&&
        yyjson_mut_obj_add_int(doc,o,"pending_objects",s.pending_objects)&&
        yyjson_mut_obj_add_uint(doc,o,"deleted_bytes",saturating_add(s.deleted_bytes,bytes))&&
        yyjson_mut_obj_add_int(doc,o,"native_deleted_objects",s.native_deleted_objects)&&
        yyjson_mut_obj_add_int(doc,o,"youdub_cleaned_tasks",tasks)&&
        yyjson_mut_obj_add_uint(doc,o,"youdub_deleted_dirs",dirs);
    if(!ok){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic numeric report unavailable");}
    yyjson_mut_doc_set_root(doc,o);*json=yyjson_mut_write(doc,0,NULL);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic numeric report unavailable");
    return 200;
}
