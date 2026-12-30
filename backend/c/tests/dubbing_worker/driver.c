#include "dubbing_worker.h"
#include "videoroll/subtitle_jobs.h"
#include "videoroll/task_control.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc,char **argv) {
    const char *db=getenv("DUB_FIXTURE_DB");
    if (argc!=5||!db||!strstr(db,"@localhost/postgres?host=%2Ftmp%2Fvr-dub-tick-")) return 2;
    vr_config c={.storage_root=getenv("DUB_STORAGE"),.youdub_runtime=getenv("DUB_RUNTIME"),
        .youdub_python="/usr/bin/python3",.youdub_bridge=getenv("DUB_BRIDGE"),.ffprobe_binary="/usr/bin/ffprobe",
        .ffmpeg_binary="/usr/bin/ffmpeg",.remote_renderer_enabled=true,.job_lease_seconds=8};
    vr_error error={0};
    vr_db_pool *pool=NULL;
    if (!vr_db_pool_open(db,!strcmp(argv[1],"tick")?1:3,3,&pool,&error)) {fprintf(stderr,"%s\n",error.message);return 1;}
    const char *action=argv[1],*task=argv[2],*flow=argv[3],*arg=argv[4];
    char *reply=NULL;
    int status=500;
    if (!strcmp(action,"tick")) {
        bool done=false;
        if (vr_dubbing_tick(pool,&c,task,flow,&done,&error)) {
            puts(done?"handed_off":"idle");status=200;
        }
    } else if (!strcmp(action,"pause")||!strcmp(action,"cancel")) {
        status=vr_dubbing_job_control(pool,task,arg,action,&error);
    } else if (!strcmp(action,"retry")) {
        status=vr_dubbing_retry_admission(pool,c.youdub_runtime,c.storage_root,task,arg,NULL,&reply,&error);
    } else if (!strcmp(action,"manual")) {
        status=vr_manual_dubbing_admission(pool,&c,task,arg,strlen(arg),NULL,&reply,&error);
    } else if (!strcmp(action,"auto")) {
        status=vr_auto_dubbing_admission(pool,task,true,&reply,&error);
    }
    if (reply) puts(reply);
    if (status!=200) fprintf(stderr,"%d %s\n",status,error.message);
    free(reply);vr_db_pool_close(pool);
    return status==200?0:1;
}
