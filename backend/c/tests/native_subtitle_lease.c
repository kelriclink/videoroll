#include "videoroll/native_subtitle_lease.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
int main(int argc,char **argv) {
    if(argc!=6)return 2;
    bool claim=!strcmp(argv[1],"claim"),holding=false;
    if(!claim&&strcmp(argv[1],"heartbeat"))return 2;
    unsigned seconds=(unsigned)strtoul(argv[5],NULL,10);
    vr_db_pool *db=NULL;vr_error e;vr_native_subtitle_lease lease;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=claim?vr_native_subtitle_claim(db,argv[3],argv[4],seconds,&lease,&holding,&e)
        :vr_native_subtitle_heartbeat(db,argv[3],argv[4],seconds,&holding,&e);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    if(claim&&holding)printf("{\"claimed\":true,\"job_id\":\"%s\",\"lease_token\":\"%s\"}\n",lease.job_id,lease.lease_token);
    else printf("{\"%s\":%s}\n",claim?"claimed":"held",holding?"true":"false");
    return 0;
}
