#define _GNU_SOURCE
#include "videoroll/subtitle_model_delete_fixture.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc,char **argv){
    static const char prefix[]="/tmp/vr-model-delete-";
    static const char *roots[]={"models","missing-root","file-root","alias-root","dangling-root",
        "absolute-root","escape-root","loop-root"};
    if(argc!=5||strncmp(argv[1],prefix,sizeof(prefix)-1U))return 2;
    bool embedding=!strcmp(argv[3],"embedding");
    if(!embedding&&strcmp(argv[3],"whisper"))return 2;
    size_t i=0;for(;i<sizeof(roots)/sizeof(roots[0]);++i)if(!strcmp(argv[2],roots[i]))break;
    if(i==sizeof(roots)/sizeof(roots[0]))return 2;
    int fd=open(argv[1],O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 2;
    vr_model_delete_fixture_result result=vr_model_delete_fixture_inspect(fd,(vr_model_delete_fixture_root)i,embedding,argv[4]);
    close(fd);
    if(result==VR_DELETE_ABSENT_OK)puts("200 {\"deleted\":true}");
    else if(result==VR_DELETE_WOULD_REMOVE)puts("WOULD_REMOVE");
    else if(result==VR_DELETE_HELD)puts("HELD");
    else printf("%d\n",(int)result);
    return 0;
}
