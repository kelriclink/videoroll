#define _GNU_SOURCE
#include "videoroll/whisper_zip_fixture.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc,char **argv){
    /* Harness creates these private temporary roots only. Never accept
     * an arbitrary model directory argument even in this test binary. */
    if((argc!=2&&argc!=3)||strncmp(argv[1],"/tmp/vr-whisper-zip-",20U))return 2;
    if(argc==3&&strcmp(argv[2],"cancel"))return 2;
    int root=open(argv[1],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(root<0)return 2;
    atomic_bool cancelled=ATOMIC_VAR_INIT(0);
    if(argc==3)atomic_store(&cancelled,1);
    uint64_t size;
    vr_zip_result result=vr_whisper_zip_fixture_extract(root,&cancelled,&size);
    close(root);
    if(result==VR_ZIP_OK)printf("OK %llu\n",(unsigned long long)size);
    else printf("HOLD %d\n",(int)result);
    return 0;
}
