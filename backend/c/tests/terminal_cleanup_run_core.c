/* Test-only terminal cleanup client; use only with private data. */
#include "videoroll/terminal_cleanup_run.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=2)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error error;vr_error_clear(&error);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,3U,2U,&db,&error))return 2;
    vr_config cfg={.storage_root=argv[1],
        .youdub_runtime=getenv("VIDEOROLL_V2_YOUDUB_RUNTIME"),
        .youdub_python=getenv("VIDEOROLL_V2_YOUDUB_PYTHON"),
        .youdub_bridge=getenv("VIDEOROLL_V2_YOUDUB_BRIDGE")};
    char *body=NULL;const char *detail=NULL;
    int status=vr_terminal_cleanup_execute(db,&cfg,NULL,&body,&detail,&error);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    bool ok=root&&yyjson_mut_obj_add_int(doc,root,"status",status)&&
        yyjson_mut_obj_add_strcpy(doc,root,"detail",detail?detail:"");
    if(ok&&body){
        yyjson_doc *parsed=yyjson_read(body,strlen(body),0);
        yyjson_mut_val *copy=parsed?yyjson_val_mut_copy(doc,yyjson_doc_get_root(parsed)):NULL;
        ok=copy&&yyjson_mut_obj_add_val(doc,root,"body",copy);
        yyjson_doc_free(parsed);
    }
    if(ok){
        yyjson_mut_doc_set_root(doc,root);
        char *text=yyjson_mut_write(doc,0,NULL);
        if(text){puts(text);free(text);}else ok=false;
    }
    yyjson_mut_doc_free(doc);free(body);vr_db_pool_close(db);return ok?0:2;
}
