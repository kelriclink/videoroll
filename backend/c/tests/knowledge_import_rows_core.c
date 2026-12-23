#include "videoroll/subtitle_knowledge_import_rows.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc==4&&!strcmp(argv[1],"--prepare")){
        char *raw=malloc(5U*1024U*1024U+1U);if(!raw)return 2;
        size_t n=fread(raw,1U,5U*1024U*1024U+1U,stdin);
        char *prepared=NULL;const char *detail=NULL;
        int status=vr_knowledge_import_prepare_row(raw,n,argv[2],strlen(argv[2]),argv[3],strlen(argv[3]),NULL,&prepared,&detail);
        printf("%d\n",status);puts(prepared?prepared:detail);
        free(prepared);free(raw);return 0;
    }
    if(argc!=5)return 2;
    char *raw=malloc(VR_KNOWLEDGE_IMPORT_FILE_MAX+2U);if(!raw)return 2;
    size_t n=fread(raw,1U,VR_KNOWLEDGE_IMPORT_FILE_MAX+1U,stdin);
    char *rows=NULL;size_t count=0;const char *detail=NULL;
    int status=vr_knowledge_import_rows(argv[1],argv[2],raw,n,argv[3],strlen(argv[3]),argv[4],strlen(argv[4]),
                                        NULL,&rows,&count,&detail);
    printf("%d %zu\n",status,count);puts(status==200&&rows?rows:detail?detail:"internal server error");
    free(raw);free(rows);return 0;
}
