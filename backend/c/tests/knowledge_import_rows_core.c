#include "videoroll/subtitle_knowledge_import_rows.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=5)return 2;
    char *raw=malloc(VR_KNOWLEDGE_IMPORT_FILE_MAX+2U);if(!raw)return 2;
    size_t n=fread(raw,1U,VR_KNOWLEDGE_IMPORT_FILE_MAX+1U,stdin);
    char *rows=NULL;size_t count=0;const char *detail=NULL;
    int status=vr_knowledge_import_rows(argv[1],argv[2],raw,n,argv[3],strlen(argv[3]),argv[4],strlen(argv[4]),
                                        NULL,&rows,&count,&detail);
    printf("%d %zu\n",status,count);puts(status==200&&rows?rows:detail?detail:"internal server error");
    free(raw);free(rows);return 0;
}
