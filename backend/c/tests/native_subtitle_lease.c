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
    bool startup=!strcmp(argv[1],"fixture-start"),fresh=!strcmp(argv[1],"fixture-start-new");
    bool okay=startup?vr_native_subtitle_refresh_fixture_start(db,argv[9],&lease,&e)
        :fresh?vr_native_subtitle_insert_fixture_start(db,argv[9],&lease,&e)
        :vr_native_subtitle_complete_snapshot(db,argv[9],&lease,&e);vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts((startup||fresh)?"{\"started\":true}":"{\"completed\":true}");return 0;
}
/* Test-only one-shot composition. Explicit synthetic DB marker is required;
 * a fixture trigger supplies the already-started mirror and arm trace token.
 * No actual stage startup, provider selection, media or background dispatch. */
static bool fixture_flag(vr_db_pool *db,const char *sql,int n,const char *const *args,
                         bool *value,vr_error *e) {
    vr_db_result *r=NULL;
    if(!vr_db_query_params(db,sql,n,args,&r,e))return false;
    const char *v=vr_db_result_value(r,0,0,NULL);
    bool valid=v&&(!strcmp(v,"t")||!strcmp(v,"f"));
    if(valid)*value=!strcmp(v,"t");
    vr_db_result_free(r);
    if(!valid)vr_error_set(e,VR_ERROR_INTERNAL,"invalid fixture flag");
    return valid;
}
static int fixture_tick(int argc,char **argv) {
    if(argc!=10||strcmp(argv[6],"SYNTHETIC_SUBTITLE_FIXTURE_V1"))return 2;
    const char *mode=argv[7];bool snapshot=!strcmp(mode,"snapshot"),
        historical=!strcmp(mode,"historical"),missing=!strcmp(mode,"missing-raw"),
        pause_only=!strcmp(mode,"pause");
    if(!snapshot&&!historical&&!missing&&!pause_only)return 2;
    if(historical&&(strlen(argv[8])!=36U||!argv[9][0]))return 2;
    vr_db_pool *db=NULL;vr_error e;vr_native_subtitle_lease lease={0};
    bool allowed=false,claimed=false,paused=false,held=false,okay=false;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    const char *args[]={argv[3],argv[4],mode};
    const char *preflight="SELECT EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
        " WHERE w.id=$2::uuid AND t.id=$1::uuid AND w.configuration->>'native_subtitle_fixture_v1'=$3"
        " AND (SELECT count(*) FROM vr2_jobs j WHERE j.workflow_id=w.id AND j.task_id=t.id AND j.stage='subtitle')=1"
        " AND ($3<>'missing-raw' OR NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='video_raw')))";
    if(!fixture_flag(db,preflight,3,args,&allowed,&e))goto done;
    if(!allowed){vr_error_set(&e,VR_ERROR_CONFLICT,"synthetic fixture marker/evidence required");goto done;}
    if(!vr_native_subtitle_claim(db,argv[3],argv[4],180U,&lease,&claimed,&e))goto done;
    if(!claimed){okay=true;goto done;}
    /* Original guard checks durable queue pause before heartbeat, and trace
     * interruption is best-effort before settlement. A lost lease is never
     * treated as successful or used to refund a different attempt. */
    if(!fixture_flag(db,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings"
        " WHERE key='workflow.global_pause'),false)",0,NULL,&paused,&e))goto done;
    if(!paused) {
        if(!vr_native_subtitle_heartbeat(db,lease.job_id,lease.lease_token,180U,&held,&e))goto done;
    }
    uint64_t interrupted=0;vr_error trace_error;
    if(!vr_native_subtitle_interrupt_trace(db,&lease,&interrupted,&trace_error))
        fprintf(stderr,"fixture trace cleanup unavailable: %s\n",trace_error.message);
    if(!paused&&!held){vr_error_set(&e,VR_ERROR_CONFLICT,"worker lease lost during fixture stage");goto done;}
    if(paused)okay=vr_native_subtitle_defer(db,&lease,VR_SUBTITLE_DEFER_GLOBAL_PAUSE,&e);
    else if(snapshot)okay=vr_native_subtitle_complete_snapshot(db,argv[5],&lease,&e);
    else if(historical)okay=vr_native_subtitle_complete_reused_srt(db,argv[5],&lease,argv[8],argv[9],&e);
    else if(missing) {
        /* Only the explicit pre-model NotFound outcome, never generic IO. */
        if(!fixture_flag(db,preflight,3,args,&allowed,&e))goto done;
        if(!allowed){vr_error_set(&e,VR_ERROR_CONFLICT,"fixture raw evidence changed");goto done;}
        okay=vr_native_subtitle_fail(db,&lease,"resource not found: raw video is missing for transcription",&e);
    } else vr_error_set(&e,VR_ERROR_CONFLICT,"fixture pause was not triggered");
done:
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    printf("{\"claimed\":%s,\"settled\":%s}\n",claimed?"true":"false",claimed?"true":"false");return 0;
}
int main(int argc,char **argv) {
    if(argc>1&&!strcmp(argv[1],"fixture-tick"))return fixture_tick(argc,argv);
    if(argc>1&&(!strcmp(argv[1],"complete-snapshot")||!strcmp(argv[1],"fixture-start")||!strcmp(argv[1],"fixture-start-new")))return complete_snapshot(argc,argv);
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
