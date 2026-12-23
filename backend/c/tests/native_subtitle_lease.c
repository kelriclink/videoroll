#include "videoroll/native_subtitle_lease.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static int settle(int argc,char **argv) {
    if(argc!=10)return 2;
    vr_native_subtitle_lease lease={0};
    char *end=NULL;
    long gen=strtol(argv[7],&end,10);
    if(!end||*end||gen<1||gen>INT32_MAX||strlen(argv[3])!=36U||strlen(argv[4])!=36U||
       strlen(argv[5])!=36U||strlen(argv[6])!=36U||strlen(argv[8])>=sizeof(lease.operation_key))return 2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);
    memcpy(lease.job_id,argv[5],37U);memcpy(lease.lease_token,argv[6],37U);
    lease.generation=(int32_t)gen;strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool deferring=!strcmp(argv[1],"defer");
    bool okay;
    if(deferring) {
        char *reason_end=NULL;long reason=strtol(argv[9],&reason_end,10);
        if(!reason_end||reason_end==argv[9]||*reason_end||reason<0||reason>INT32_MAX) {vr_db_pool_close(db);return 2;}
        okay=vr_native_subtitle_defer(db,&lease,(vr_native_subtitle_defer_reason)reason,&e);
    } else okay=vr_native_subtitle_fail(db,&lease,argv[9],&e);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts(deferring?"{\"deferred\":true}":"{\"failed_attempt_settled\":true}");return 0;
}
static int interrupt_trace(int argc,char **argv) {
    if(argc!=6||strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[5])!=36U)return 2;
    vr_native_subtitle_lease lease={0};vr_db_pool *db=NULL;vr_error e;uint64_t changed=0;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.job_id,argv[4],37U);memcpy(lease.lease_token,argv[5],37U);
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=vr_native_subtitle_interrupt_trace(db,&lease,&changed,&e);vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    printf("%llu\n",(unsigned long long)changed);return 0;
}
static int complete_srt(int argc,char **argv) {
    if(argc!=12||strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[5])!=36U||strlen(argv[6])!=36U||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key))return 2;
    vr_native_subtitle_lease lease={0};char *end=NULL;long gen=strtol(argv[7],&end,10);
    if(!end||*end||gen<1||gen>INT32_MAX)return 2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);memcpy(lease.job_id,argv[5],37U);
    memcpy(lease.lease_token,argv[6],37U);lease.generation=(int32_t)gen;strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=vr_native_subtitle_complete_reused_srt(db,argv[11],&lease,argv[9],argv[10],&e);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts("{\"completed\":true}");return 0;
}
static int register_srt(int argc,char **argv) {
    if(argc!=12||strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[5])!=36U||strlen(argv[6])!=36U||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key))return 2;
    vr_native_subtitle_lease lease={0};char *end=NULL;
    long gen=strtol(argv[7],&end,10);
    if(!end||*end||gen<1||gen>INT32_MAX)return 2;
    unsigned long long bytes=strtoull(argv[10],&end,10);
    if(!end||*end||!bytes||bytes>UINT64_MAX)return 2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);memcpy(lease.job_id,argv[5],37U);
    memcpy(lease.lease_token,argv[6],37U);lease.generation=(int32_t)gen;strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=vr_native_subtitle_register_srt(db,argv[11],&lease,argv[9],(uint64_t)bytes,&e);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts("{\"registered\":true}");return 0;
}
static int complete_snapshot(int argc,char **argv) {
    if(argc!=10||strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[5])!=36U||strlen(argv[6])!=36U||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key))return 2;
    vr_native_subtitle_lease lease={0};char *end=NULL;long gen=strtol(argv[7],&end,10);
    if(!end||*end||gen<1||gen>INT32_MAX)return 2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);memcpy(lease.job_id,argv[5],37U);
    memcpy(lease.lease_token,argv[6],37U);lease.generation=(int32_t)gen;strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=vr_native_subtitle_complete_snapshot(db,argv[9],&lease,&e);vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts("{\"completed\":true}");return 0;
}
int main(int argc,char **argv) {
    if(argc>1&&!strcmp(argv[1],"complete-snapshot"))return complete_snapshot(argc,argv);
    if(argc>1&&!strcmp(argv[1],"register-srt"))return register_srt(argc,argv);
    if(argc>1&&!strcmp(argv[1],"complete-srt"))return complete_srt(argc,argv);
    if(argc>1&&!strcmp(argv[1],"interrupt-trace"))return interrupt_trace(argc,argv);
    if(argc>1&&(!strcmp(argv[1],"fail")||!strcmp(argv[1],"defer")))return settle(argc,argv);
    if(argc==6&&!strcmp(argv[1],"claim-fail")) {
        vr_db_pool *db=NULL;vr_error e;vr_native_subtitle_lease lease;bool claimed=false;
        if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
        bool okay=vr_native_subtitle_claim(db,argv[3],argv[4],180U,&lease,&claimed,&e);
        if(okay&&claimed)okay=vr_native_subtitle_fail(db,&lease,argv[5],&e);
        vr_db_pool_close(db);
        if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
        if(!claimed)return 3;
        puts("{\"claimed_and_failed\":true}");return 0;
    }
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
