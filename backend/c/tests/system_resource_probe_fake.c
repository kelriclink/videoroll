#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
/* Synthetic command fixture, never reads real device or process data. */
static int valid_args(int argc,char **argv){
    const char *name=strrchr(argv[0],'/');name=name?name+1:argv[0];
    if(!strcmp(name,"df"))
        return argc==4&&!strcmp(argv[1],"-Pk")&&!strcmp(argv[2],"--")&&!strcmp(argv[3],"/synthetic media;not-a-shell");
    if(!strcmp(name,"nvidia-smi"))
        return argc==3&&!strcmp(argv[2],"--format=csv,noheader,nounits")&&
            (!strcmp(argv[1],"--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw")||
             !strcmp(argv[1],"--query-compute-apps=pid,used_memory"));
    return 0;
}
static void pidfile(const char *name){
    FILE *f=fopen(name,"w");if(f){fprintf(f,"%ld %ld\n",(long)getpid(),(long)getpgrp());fclose(f);}
}
int main(int argc,char **argv){
    const char *locale=getenv("LC_ALL");
    if(!locale||strcmp(locale,"C")||!valid_args(argc,argv))return 99;
    FILE *f=fopen("scenario","r");char mode[64]={0};if(!f)return 99;
    if(!fgets(mode,sizeof(mode),f)){fclose(f);return 99;}fclose(f);
    mode[strcspn(mode,"\r\n")]=0;
    pidfile("leader.pid");
    if(!strcmp(mode,"envfd")){
        if(getenv("VR_PROBE_LEAK_SENTINEL")||fcntl(199,F_GETFD)!=-1||errno!=EBADF)return 98;
        printf("synthetic\n");return 0;
    }
    if(!strcmp(mode,"ok")){fprintf(stderr,"synthetic ignored stderr\n");printf("synthetic\n");return 0;}
    if(!strcmp(mode,"empty"))return 0;
    if(!strcmp(mode,"nul")){const char x[]={'a',0,'b'};fwrite(x,1,sizeof(x),stdout);return 0;}
    if(!strcmp(mode,"utf8")){printf("synthetic 中\n");return 0;}
    if(!strcmp(mode,"badutf8")){fputc(0xff,stdout);return 0;}
    if(!strcmp(mode,"failed")){printf("synthetic\n");return 1;}
    if(!strcmp(mode,"exact")||!strcmp(mode,"oversize")){
        size_t n=128U*1024U+(mode[0]=='o'?1U:0U);
        char block[1024];memset(block,'x',sizeof(block));
        while(n){size_t part=n<sizeof(block)?n:sizeof(block);if(fwrite(block,1,part,stdout)!=part)return 1;n-=part;}
        return 0;
    }
    if(!strcmp(mode,"timeout")||!strcmp(mode,"closed")){
        if(mode[0]=='c')close(STDOUT_FILENO);
        sleep(20);return 0;
    }
    if(!strcmp(mode,"descendant")||!strcmp(mode,"descendant_closed")){
        pid_t pid=fork();if(pid<0)return 99;
        if(!pid){
            pidfile("child.pid");
            if(!strcmp(mode,"descendant_closed"))close(STDOUT_FILENO);
            sleep(20);_exit(0);
        }
        /* Ensure child has registered before parent exits. */
        for(unsigned int i=0;i<100U;++i){if(access("child.pid",F_OK)==0)return 0;struct timespec t={.tv_nsec=1000000L};(void)nanosleep(&t,NULL);}
        return 99;
    }
    return 99;
}
