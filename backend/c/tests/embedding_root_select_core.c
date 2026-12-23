#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=3)return 2;
    vr_error e;vr_error_clear(&e);
    vr_json_document *cfg=NULL,*req=NULL;
    if(!vr_json_parse(argv[1],strlen(argv[1]),65536,&cfg,&e)||
       !vr_json_parse(argv[2],strlen(argv[2]),65536,&req,&e))return 2;
    const char *saved=NULL,*supplied=NULL;size_t sn=0U,pn=0U;
    (void)vr_json_object_string(cfg,"rag_embedding_model_dir",&saved,&sn);
    (void)vr_json_object_string(req,"model_dir",&supplied,&pn);
    char *root=NULL;int status=vr_subtitle_embedding_root_select(saved,sn,supplied,pn,&root);
    if(status!=200)return 2;
    puts(root?root:"[]");
    free(root);vr_json_document_free(cfg);vr_json_document_free(req);return 0;
}
