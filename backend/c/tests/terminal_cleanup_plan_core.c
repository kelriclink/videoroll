/* Private test client for the read-only terminal cleanup plan. */
#include "videoroll/terminal_cleanup_plan.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char **argv){
    if(argc<2)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error error;vr_error_clear(&error);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&error))return 2;
    vr_cleanup_task_plan plan={0};
    bool ok=vr_terminal_cleanup_plan_read(db,argv[1],(const char *const *)(argv+2),
                                          (size_t)(argc-2),NULL,&plan,&error);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    yyjson_mut_val *keys=obj?yyjson_mut_obj_add_arr(doc,obj,"keys"):NULL;
    bool built=keys&&yyjson_mut_obj_add_bool(doc,obj,"ok",ok)&&
        yyjson_mut_obj_add_bool(doc,obj,"selected",plan.parent_selected)&&
        yyjson_mut_obj_add_bool(doc,obj,"terminal",plan.parent_terminal)&&
        yyjson_mut_obj_add_bool(doc,obj,"busy",plan.parent_busy)&&
        yyjson_mut_obj_add_bool(doc,obj,"batch_safe",plan.native_batch_safe)&&
        yyjson_mut_obj_add_bool(doc,obj,"fenced",plan.reference_fence_observed)&&
        yyjson_mut_obj_add_uint(doc,obj,"assets",plan.assets)&&
        yyjson_mut_obj_add_uint(doc,obj,"subtitles",plan.subtitles);
    for(size_t i=0;built&&i<plan.count;i++){
        yyjson_mut_val *row=yyjson_mut_obj(doc);
        built=row&&yyjson_mut_obj_add_strcpy(doc,row,"key",plan.keys[i].key)&&
            yyjson_mut_obj_add_int(doc,row,"kind",plan.keys[i].kind)&&
            yyjson_mut_obj_add_bool(doc,row,"explicit",plan.keys[i].explicit_row)&&
            yyjson_mut_arr_append(keys,row);
    }
    if(built){
        yyjson_mut_doc_set_root(doc,obj);
        char *text=yyjson_mut_write(doc,0,NULL);
        if(!text)built=false;
        else {puts(text);free(text);}
    }
    yyjson_mut_doc_free(doc);
    vr_terminal_cleanup_plan_clear(&plan);
    vr_db_pool_close(db);
    return built?0:2;
}
