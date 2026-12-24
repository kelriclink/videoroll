#define _POSIX_C_SOURCE 200809L
#include "videoroll/native_subtitle_lease.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <net/if.h>
extern char **environ;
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
/* fixture-start-new is strictly test-driver-only. Refuse before libpq
 * connection unless the literal disposable PG fixture shape and temp root
 * match the local synthetic harness. No URI options, DNS, socket or secrets
 * logging; this is defense in depth, not DB identity attestation. */
static bool new_start_fixture_boundary(const char *dsn,const char *root) {
    static const char prefix[]="postgresql://postgres:",host[]="@127.0.0.1:",
        suffix[]="/postgres",path[]="/tmp/vr-native-subtitle-start-new-";
    const char *endpoint=getenv("VIDEOROLL_V2_ASR_ENDPOINT"),*model=getenv("VIDEOROLL_V2_ASR_MODEL");
    if(!endpoint||strcmp(endpoint,"http://127.0.0.1:1/audio/transcriptions")||
       !model||strcmp(model,"synthetic-subtitle-start-v1")||
       strncmp(dsn,prefix,sizeof(prefix)-1U))return false;
    /* Explicit disposable URI only. No inherited PG* libpq options,
     * including hostaddr/service/passfile; inspect names, not values. */
    for(char **entry=environ;entry&&*entry;++entry)
        if((*entry)[0]=='P'&&(*entry)[1]=='G')return false;
    const char *p=dsn+sizeof(prefix)-1U;
    if(strlen(p)<32U||strspn(p,"0123456789abcdef")!=32U)return false;
    p+=32U;
    if(strncmp(p,host,sizeof(host)-1U))return false;
    p+=sizeof(host)-1U;
    size_t digits=strspn(p,"0123456789");
    if(digits<4U||digits>5U||p[0]=='0'||strcmp(p+digits,suffix))return false;
    unsigned long port=strtoul(p,NULL,10);
    if(port<=1024UL||port>65535UL)return false;
    if(strncmp(root,path,sizeof(path)-1U))return false;
    const char *name=root+sizeof(path)-1U;
    if(!*name||strspn(name,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_")!=strlen(name))return false;
    struct stat st;
    return lstat(root,&st)==0&&S_ISDIR(st.st_mode)&&st.st_uid==geteuid()&&
        (st.st_mode&07777)==0700;
}
static int complete_snapshot(int argc,char **argv) {
    if(argc!=10||strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[5])!=36U||strlen(argv[6])!=36U||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key))return 2;
    vr_native_subtitle_lease lease={0};char *end=NULL;long gen=strtol(argv[7],&end,10);
    if(!end||*end||gen<1||gen>INT32_MAX)return 2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);memcpy(lease.job_id,argv[5],37U);
    memcpy(lease.lease_token,argv[6],37U);lease.generation=(int32_t)gen;strcpy(lease.operation_key,argv[8]);
    bool startup=!strcmp(argv[1],"fixture-start"),fresh=!strcmp(argv[1],"fixture-start-new");
    if(fresh&&!new_start_fixture_boundary(argv[2],argv[9])) {
        fprintf(stderr,"synthetic startup fixture connection/root marker required\n");return 2;
    }
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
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
/* Separate Unix-only fixture entry: do not widen the existing TCP fixture
 * or production worker. The expected DSN contains the sole private socket
 * directory, encoded with literal %2F separators, and no extra options. */
static bool tick_new_boundary(const char *dsn,const char *root) {
    static const char prefix[]="postgresql://postgres:";
    static const char root_prefix[]="/tmp/vr-native-subtitle-tick-new-";
    const char *endpoint=getenv("VIDEOROLL_V2_ASR_ENDPOINT"),*model=getenv("VIDEOROLL_V2_ASR_MODEL");
    if(!endpoint||strcmp(endpoint,"http://127.0.0.1:1/audio/transcriptions")||
       !model||strcmp(model,"synthetic-subtitle-start-v1")||
       strncmp(root,root_prefix,sizeof(root_prefix)-1U)||strncmp(dsn,prefix,sizeof(prefix)-1U))return false;
    for(char **entry=environ;entry&&*entry;++entry)
        if((*entry)[0]=='P'&&(*entry)[1]=='G')return false;
    const char *name=root+sizeof(root_prefix)-1U;
    if(!*name||strlen(name)>20U||strspn(name,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_")!=strlen(name))return false;
    struct stat st;
    if(lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&07777)!=0700)return false;
    char dir[108],sock[108],suffix[160];
    int n=snprintf(dir,sizeof(dir),"%s/pg",root);
    /* The postgres image may chown the mounted socket directory;
     * ownership is fenced by the private parent, not the container UID. */
    if(n<0||(size_t)n>=sizeof(dir)||lstat(dir,&st)||!S_ISDIR(st.st_mode))return false;
    n=snprintf(sock,sizeof(sock),"%s/.s.PGSQL.5432",dir);
    if(n<0||(size_t)n>=sizeof(sock)||lstat(sock,&st)||!S_ISSOCK(st.st_mode))return false;
    n=snprintf(suffix,sizeof(suffix),"@localhost/postgres?host=%%2Ftmp%%2Fvr-native-subtitle-tick-new-%s%%2Fpg",name);
    if(n<0||(size_t)n>=sizeof(suffix))return false;
    const char *p=dsn+sizeof(prefix)-1U;
    return strlen(p)>=32U&&strspn(p,"0123456789abcdef")==32U&&!strcmp(p+32U,suffix);
}

static int fixture_tick_new(int argc,char **argv) {
    if(argc!=9||strcmp(argv[6],"SYNTHETIC_SUBTITLE_FIXTURE_V1")||
       strlen(argv[3])!=36U||strlen(argv[4])!=36U||strlen(argv[7])!=36U||
       !argv[8][0]||!tick_new_boundary(argv[2],argv[5])) {
        fputs("synthetic Unix-only startup tick boundary required\n",stderr);return 2;
    }
    char key[80];
    int n=snprintf(key,sizeof(key),"sub/%s/historical.srt",argv[3]);
    if(n<0||(size_t)n>=sizeof(key)||strcmp(key,argv[8]))return 2;
    vr_db_pool *db=NULL;vr_error e;vr_native_subtitle_lease lease={0};
    bool allowed=false,claimed=false,paused=false,held=false,okay=false;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    const char *args[]={argv[3],argv[4]};
    const char *preflight="SELECT EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
        " WHERE w.id=$2::uuid AND t.id=$1::uuid AND t.source_type='local' AND t.runtime_owner='rust'"
        " AND w.configuration='{\"auto_publish\":false,\"auto_dub_p2\":false,\"auto_publish_platforms\":[],"
        "\"subtitle\":{\"youtube_subtitle_mode\":\"off\"},\"native_subtitle_fixture_v1\":\"startup_new\"}'::jsonb"
        " AND (SELECT count(*) FROM vr2_jobs j WHERE j.workflow_id=w.id AND j.task_id=t.id AND j.stage='subtitle')=1)";
    if(!fixture_flag(db,preflight,2,args,&allowed,&e))goto done;
    if(!allowed){vr_error_set(&e,VR_ERROR_CONFLICT,"synthetic startup tick marker/evidence required");goto done;}
    if(!vr_native_subtitle_claim(db,argv[3],argv[4],180U,&lease,&claimed,&e))goto done;
    if(!claimed){okay=true;goto done;}
    if(!fixture_flag(db,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings"
        " WHERE key='workflow.global_pause'),false)",0,NULL,&paused,&e))goto done;
    if(!paused&&!vr_native_subtitle_heartbeat(db,lease.job_id,lease.lease_token,180U,&held,&e))goto done;
    /* Rust starts the original mirror within the stage future. Trace
     * interruption follows stage execution, before terminal settlement. */
    bool started=!paused&&held&&vr_native_subtitle_insert_fixture_start(db,argv[5],&lease,&e);
    uint64_t interrupted=0;vr_error trace_error;
    if(!vr_native_subtitle_interrupt_trace(db,&lease,&interrupted,&trace_error))
        fprintf(stderr,"fixture trace cleanup unavailable: %s\n",trace_error.message);
    if(!paused&&!held){vr_error_set(&e,VR_ERROR_CONFLICT,"worker lease lost during fixture stage");goto done;}
    if(paused)okay=vr_native_subtitle_defer(db,&lease,VR_SUBTITLE_DEFER_GLOBAL_PAUSE,&e);
    else if(started)
        okay=vr_native_subtitle_complete_reused_srt(db,argv[5],&lease,argv[7],argv[8],&e);
done:
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    printf("{\"claimed\":%s,\"settled\":%s}\n",claimed?"true":"false",claimed?"true":"false");return 0;
}
/* Private Unix-only explicit claimed startup test; does not claim, settle,
 * append or register a log. No legacy driver modes are broadened. */
static bool canonical_fixture_uuid(const char *text) {
    if(strlen(text)!=36U)return false;
    for(size_t i=0;i<36U;++i) {
        if(i==8U||i==13U||i==18U||i==23U) {if(text[i]!='-')return false;}
        else if(!strchr("0123456789abcdef",text[i]))return false;
    }
    return true;
}
/* New-mode-only actual network namespace and owned PG marker guards.
 * The outer runner captures the real pre-unshare namespace identity; both
 * this process and the Python harness must differ from it and PID 1. */
static bool fixture_fresh_netns(void) {
    const char *parent=getenv("VIDEOROLL_B65_PARENT_NETNS");
    if(!parent||strncmp(parent,"net:[",5U))return false;
    size_t digits=strspn(parent+5U,"0123456789");
    if(digits==0U||digits>20U||strcmp(parent+5U+digits,"]"))return false;
    char self[64],pid1[64];
    ssize_t a=readlink("/proc/self/ns/net",self,sizeof(self)-1U);
    ssize_t b=readlink("/proc/1/ns/net",pid1,sizeof(pid1)-1U);
    if(a<=0||b<=0||(size_t)a>=sizeof(self)-1U||(size_t)b>=sizeof(pid1)-1U)return false;
    self[a]='\0';pid1[b]='\0';
    if(!strcmp(self,parent)||!strcmp(self,pid1))return false;
    struct if_nameindex *interfaces=if_nameindex();
    if(!interfaces)return false;
    bool okay=interfaces[0].if_index!=0U&&interfaces[0].if_name&&
        !strcmp(interfaces[0].if_name,"lo")&&interfaces[1].if_index==0U&&interfaces[1].if_name==NULL;
    if_freenameindex(interfaces);return okay;
}
static bool fixture_fresh_db_identity(vr_db_pool *db,const char *marker,vr_error *error) {
    vr_db_result *row=NULL;
    bool queried=vr_db_query_params(db,
        "SELECT 1 WHERE EXISTS(SELECT 1 FROM fixture_b65_private_identity WHERE marker=$1)"
        " AND (SELECT count(*) FROM fixture_b65_private_identity)=1",
        1,(const char *const[]){marker},&row,error);
    const char *value=queried&&vr_db_result_rows(row)==1U?vr_db_result_value(row,0,0,NULL):NULL;
    bool okay=value&&!strcmp(value,"1");
    vr_db_result_free(row);
    if(queried&&!okay)vr_error_set(error,VR_ERROR_CONFLICT,"private fresh-log fixture identity unavailable");
    return okay;
}
static int fixture_fresh_log_start(int argc,char **argv) {
    const char *marker=getenv("VIDEOROLL_B65_PRIVATE_ID");
    if(argc!=11||strcmp(argv[10],"SYNTHETIC_SUBTITLE_FRESH_LOG_V1")||
       !canonical_fixture_uuid(argv[3])||!canonical_fixture_uuid(argv[4])||
       !canonical_fixture_uuid(argv[5])||!canonical_fixture_uuid(argv[6])||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key)||
       strcmp(argv[7],"2")||!tick_new_boundary(argv[2],argv[9])||
       !fixture_fresh_netns()||!marker||strlen(marker)!=64U||
       strspn(marker,"0123456789abcdef")!=64U)return 2;
    char op[64];int n=snprintf(op,sizeof(op),"ordinary-test:%s",argv[5]);
    if(n<0||(size_t)n>=sizeof(op)||strcmp(op,argv[8]))return 2;
    vr_native_subtitle_lease lease={0};lease.generation=2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);
    memcpy(lease.job_id,argv[5],37U);memcpy(lease.lease_token,argv[6],37U);
    strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=fixture_fresh_db_identity(db,marker,&e)&&
        vr_native_subtitle_insert_fixture_fresh_log_start(db,argv[9],&lease,&e);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts("{\"header_created\":true,\"mirror_started\":true}");return 0;
}
/* Synthetic continuation only: the opaque inode survives both startup
 * commits in this process. An optional private advisory observation
 * barrier is after startup and before append; it cannot manufacture a mirror. */
static int fixture_fresh_log_append(int argc,char **argv) {
    const char *marker=getenv("VIDEOROLL_B65_PRIVATE_ID");
    if(argc!=12||strcmp(argv[10],"SYNTHETIC_SUBTITLE_FRESH_LOG_APPEND_V1")||
       (strcmp(argv[11],"direct")&&strcmp(argv[11],"barrier"))||
       !canonical_fixture_uuid(argv[3])||!canonical_fixture_uuid(argv[4])||
       !canonical_fixture_uuid(argv[5])||!canonical_fixture_uuid(argv[6])||
       strlen(argv[8])>=sizeof(((vr_native_subtitle_lease*)0)->operation_key)||
       strcmp(argv[7],"2")||!tick_new_boundary(argv[2],argv[9])||
       !fixture_fresh_netns()||!marker||strlen(marker)!=64U||
       strspn(marker,"0123456789abcdef")!=64U)return 2;
    char op[64];int n=snprintf(op,sizeof(op),"ordinary-test:%s",argv[5]);
    if(n<0||(size_t)n>=sizeof(op)||strcmp(op,argv[8]))return 2;
    vr_native_subtitle_lease lease={0};lease.generation=2;
    memcpy(lease.task_id,argv[3],37U);memcpy(lease.workflow_id,argv[4],37U);
    memcpy(lease.job_id,argv[5],37U);memcpy(lease.lease_token,argv[6],37U);
    strcpy(lease.operation_key,argv[8]);
    vr_db_pool *db=NULL;vr_error e;vr_db_result *row=NULL;
    vr_native_subtitle_fixture_owned_log *owned=NULL;
    if(!vr_db_pool_open(argv[2],1U,10U,&db,&e)){fprintf(stderr,"%s\n",e.message);return 1;}
    bool okay=fixture_fresh_db_identity(db,marker,&e)&&
        vr_native_subtitle_fixture_owned_log_start(db,argv[9],&lease,&owned,&e);
    if(okay&&!strcmp(argv[11],"barrier"))
        okay=vr_db_query_params(db,"SELECT pg_advisory_xact_lock(66006001)",0,NULL,&row,&e);
    vr_db_result_free(row);
    if(okay)okay=vr_native_subtitle_fixture_owned_log_append(db,owned,&e);
    vr_native_subtitle_fixture_owned_log_finish(owned);
    vr_db_pool_close(db);
    if(!okay){fprintf(stderr,"%s\n",e.message);return 1;}
    puts("{\"header_created\":true,\"mirror_started\":true,\"log_registered\":true}");return 0;
}
int main(int argc,char **argv) {
    if(argc>1&&!strcmp(argv[1],"fixture-start-fresh-log-append"))return fixture_fresh_log_append(argc,argv);
    if(argc>1&&!strcmp(argv[1],"fixture-start-fresh-log"))return fixture_fresh_log_start(argc,argv);
    if(argc>1&&!strcmp(argv[1],"fixture-tick-new"))return fixture_tick_new(argc,argv);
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
