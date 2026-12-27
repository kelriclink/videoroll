#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_stage.h"
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char **argv){
    if(argc<3)return 2;
    int root=open(argv[2],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(root<0)return 2;
    vr_error e;vr_error_clear(&e);bool ok=false;
    if(!strcmp(argv[1],"recover")&&argc==3){
        ok=vr_terminal_stage_recover(root,NULL,NULL,NULL,&e);
        printf("{\"ok\":%s}\n",ok?"true":"false");
    }else if((!strcmp(argv[1],"stage")||!strcmp(argv[1],"kill"))&&argc==4){
        vr_terminal_stage stage={0};uint64_t released=0;
        vr_terminal_file_result result=vr_terminal_stage_file(root,"test-owner",1,argv[3],NULL,&stage,&released,&e);
        if(!strcmp(argv[1],"kill")&&result==VR_TERMINAL_FILE_REMOVED)raise(SIGKILL);
        printf("{\"result\":%d,\"moved\":%s,\"name\":\"%s\",\"released\":%llu}\n",
            (int)result,stage.moved?"true":"false",stage.name,(unsigned long long)released);
    }else if((!strcmp(argv[1],"discard")||!strcmp(argv[1],"restore"))&&argc==4){
        vr_terminal_stage stage={0};snprintf(stage.name,sizeof(stage.name),"%s",argv[3]);stage.moved=true;
        ok=vr_terminal_stage_settle(root,&stage,!strcmp(argv[1],"restore"),&e);
        printf("{\"ok\":%s,\"moved\":%s}\n",ok?"true":"false",stage.moved?"true":"false");
    }else {close(root);return 2;}
    close(root);return 0;
}
