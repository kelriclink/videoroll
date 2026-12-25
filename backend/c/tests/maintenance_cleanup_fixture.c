#include "videoroll/maintenance_cleanup_fixture.h"
#include "videoroll/storage.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool outcome(const char *path,uint64_t size,vr_cleanup_dir_result *out,void *ctx){
    size_t *n=ctx;++*n;assert(size==10U);
    *out=!strcmp(path,"subtitle/changed")?VR_CLEANUP_DIR_CHANGED:VR_CLEANUP_DIR_DELETED;
    return true;
}
static void pure(void){
    const char *detail=NULL;
    assert(vr_cleanup_production_gate(true,false,&detail)==409&&detail);
    assert(vr_cleanup_production_gate(true,true,&detail)==409&&detail);
    assert(vr_cleanup_production_gate(false,false,&detail)==409&&detail);
    assert(vr_cleanup_production_gate(false,true,&detail)==409&&detail);
    const char *before="{\"entries\":[{\"rel_path\":\"subtitle/changed\",\"reclaimable\":true,\"size_bytes\":10},"
      "{\"rel_path\":\"render/good\",\"reclaimable\":true,\"size_bytes\":10}]}";
    const char *after="{\"entries\":[]}";
    vr_error e={0};char *receipt=NULL;size_t count=0;
    assert(vr_cleanup_fixture_workdir_receipt(before,after,outcome,&count,NULL,&receipt,&e)&&count==2U);
    yyjson_doc *doc=yyjson_read(receipt,strlen(receipt),0);assert(doc);
    yyjson_val *r=yyjson_doc_get_root(doc);
    assert(yyjson_get_uint(yyjson_obj_get(r,"deleted_dirs"))==1U);
    assert(yyjson_get_uint(yyjson_obj_get(r,"deleted_bytes"))==10U);
    assert(yyjson_arr_size(yyjson_obj_get(r,"errors"))==1U);
    assert(!strcmp(yyjson_get_str(yyjson_arr_get_first(yyjson_obj_get(r,"deleted_paths"))),"render/good"));
    yyjson_doc_free(doc);free(receipt);
}
static void owned_fs(void){
    /* The old bare generated-root path cannot mint operator authority.
     * No actual directory/file creation, stage, restore or finalize in
     * this smoke. Full effect fixture needs separate reviewed supervisor. */
    vr_error e={0};vr_cleanup_fixture_fs *fs=NULL;const char *root=NULL;
    assert(!vr_cleanup_fixture_fs_create(&fs,&root,&e)&&!fs&&!root);
    assert(!vr_cleanup_fixture_fs_bind_draft(NULL,NULL,VR_CLEANUP_SCOPE_TERMINAL,&fs,&root,&e)&&!fs&&!root);
    vr_cleanup_fixture_stage *stage=NULL;assert(!vr_cleanup_fixture_stage_key(NULL,"render/example",NULL,&stage,&e)&&!stage);
    uint64_t bytes=0;assert(!vr_cleanup_fixture_finalize(&stage,&bytes,&e)&&!bytes);
    assert(vr_cleanup_fixture_fs_close_checked_draft(&fs,&e)&&!fs);
}
int main(int argc,char **argv){
    if(argc==1){pure();return 0;}
    if(argc==2&&!strcmp(argv[1],"--owned-fs")){owned_fs();return 0;}
    return 2;
}
