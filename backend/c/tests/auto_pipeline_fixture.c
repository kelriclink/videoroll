/* Reuse the loopback-only wire adapter for production queue ticks. */
#define main wire_main
#include "bilibili_native_queue_fixture.c"
#undef main
#include "../src/services/dubbing_skip.h"
#include "videoroll/publish_skip.h"
int main(int argc,char **argv){
    if(argc!=5||(!strcmp(argv[4],"subtitles")||!strcmp(argv[4],"p2")))return wire_main(argc,argv);
    assert(!strcmp(argv[4],"dub")||!strcmp(argv[4],"skip"));
    assert(!strncmp(argv[1],"postgresql://postgres:",22)&&strstr(argv[1],"@localhost/postgres?host=%2Ftmp%2Fvr-bili-native-"));
    vr_error error={0};vr_db_pool *db=NULL;bool worked=false;
    assert(vr_db_pool_open(argv[1],1,3,&db,&error));
    bool ok=!strcmp(argv[4],"dub")?vr_dubbing_skip_tick(db,NULL,NULL,&worked,&error):vr_publish_skip_tick(db,&worked,&error);
    printf("%d\n",worked);if(!ok)fprintf(stderr,"%s\n",error.message);
    vr_db_pool_close(db);return ok?0:1;
}
