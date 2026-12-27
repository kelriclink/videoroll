/* Test-only orphan scanner; never deletes any files. */
#include "videoroll/terminal_cleanup_fs.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char **argv){
    if(argc!=3)return 2;
    vr_error error;vr_error_clear(&error);
    vr_terminal_orphans out={0};
    bool ok=vr_terminal_orphans_scan(argv[1],argv[2],NULL,&out,&error);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    yyjson_mut_val *keys=root?yyjson_mut_obj_add_arr(doc,root,"keys"):NULL;
    bool built=keys&&yyjson_mut_obj_add_bool(doc,root,"ok",ok);
    for(size_t i=0;built&&i<out.count;i++)
        built=yyjson_mut_arr_append(keys,yyjson_mut_strcpy(doc,out.keys[i]));
    if(built){
        yyjson_mut_doc_set_root(doc,root);
        char *text=yyjson_mut_write(doc,0,NULL);
        if(!text)built=false;
        else {puts(text);free(text);}
    }
    yyjson_mut_doc_free(doc);
    vr_terminal_orphans_clear(&out);
    return built?0:2;
}
