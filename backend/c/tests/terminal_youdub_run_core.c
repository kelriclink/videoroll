/* Exercise the production runner with a deterministic database boundary. */
#include "videoroll/terminal_cleanup_lock.h"
#include "videoroll/terminal_cleanup_page.h"
#include "videoroll/terminal_cleanup_run.h"
#include "videoroll/terminal_youdub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vr_db_pool { bool receipt; };
struct vr_db_transaction { bool active, pending; };
struct vr_db_result { unsigned long affected; };
static vr_db_pool pool;
static vr_db_transaction tx;
static vr_db_result inserted;
static unsigned commits, rollbacks, lease_checks, phase;
static const char *mode;
static vr_terminal_youdub_candidate candidate={
    .task="a0000000-0000-4000-8000-000000000021",
    .flow="b0000000-0000-4000-8000-000000000021",
    .job="c0000000-0000-4000-8000-000000000021"
};
static const char owner[]="rust:fixture";

#define REQUIRE(expr) do { if(!(expr)){fprintf(stderr,"fixture check failed: %s\n",#expr);exit(2);} } while(0)

int __wrap_vr_terminal_cleanup_acquire(vr_db_pool *db,vr_terminal_cleanup_lease *lease,
                                       const char **detail,vr_error *e){
    (void)detail;(void)e;
    REQUIRE(db==&pool&&!lease->held&&phase==0U);
    strcpy(lease->owner,owner);lease->held=true;lease->ttl_seconds=60;
    return 200;
}
bool __wrap_vr_terminal_cleanup_renew(vr_db_pool *db,vr_terminal_cleanup_lease *lease,vr_error *e){
    (void)e;
    REQUIRE(db==&pool&&lease->held&&!strcmp(lease->owner,owner));
    if(tx.active)++lease_checks;
    return true;
}
bool __wrap_vr_terminal_cleanup_release(vr_db_pool *db,vr_terminal_cleanup_lease *lease,vr_error *e){
    (void)e;
    REQUIRE(db==&pool&&lease->held&&!tx.active&&phase==3U);
    lease->held=false;
    phase=0;
    return true;
}
bool __wrap_vr_terminal_cleanup_page_read(vr_db_pool *db,const char *after_time,const char *after_id,
                                        const atomic_bool *cancel,vr_terminal_cleanup_page *page,vr_error *e){
    (void)cancel;(void)e;
    REQUIRE(db==&pool&&!after_time&&!after_id&&phase==1U);
    page->count=0;
    return true;
}
bool __wrap_vr_terminal_youdub_candidates(vr_db_pool *db,const atomic_bool *cancel,
                                          vr_terminal_youdub_page *page,vr_error *e){
    (void)cancel;(void)e;
    REQUIRE(db==&pool&&!tx.active&&phase==2U);
    page->count=db->receipt?0U:1U;page->rows[0]=candidate;
    return true;
}
bool __wrap_vr_terminal_youdub_lock(vr_db_pool *db,const vr_terminal_youdub_candidate *c,
                                    const atomic_bool *cancel,vr_db_transaction **locked,vr_error *e){
    (void)cancel;(void)e;
    REQUIRE(db==&pool&&!tx.active&&!db->receipt&&vr_terminal_youdub_identity(c));
    tx.active=true;tx.pending=false;*locked=&tx;lease_checks=0;
    return true;
}
bool __wrap_vr_db_query_params(vr_db_pool *db,const char *sql,int n,const char *const p[],
                               vr_db_result **result,vr_error *e){
    (void)e;
    REQUIRE(db==&pool&&!tx.active&&n==3&&strstr(sql,"manual_progress"));
    REQUIRE(!strcmp(p[0],"orchestrator.storage_resource_cleanup")&&!strcmp(p[1],owner));
    if(strstr(p[2],"shared")){REQUIRE(phase==0U);phase=1;}
    if(strstr(p[2],"phase")&&strstr(p[2],"youdub")&&!strstr(p[2],"shared")){
        REQUIRE(phase==1U);phase=2;
    }
    if(strstr(p[2],"done")||strstr(p[2],"failed")){REQUIRE(phase==2U);phase=3;}
    printf("{\"progress\":%s}\n",p[2]);
    *result=NULL;
    return true;
}
bool __wrap_vr_db_transaction_query(vr_db_transaction *locked,const char *sql,int n,
                                    const char *const p[],vr_db_result **result,vr_error *e){
    (void)e;
    REQUIRE(locked==&tx&&tx.active&&!tx.pending&&n==7&&lease_checks>=2U);
    REQUIRE(strstr(sql,"FOR UPDATE")&&strstr(sql,"$7::text"));
    REQUIRE(!strcmp(p[0],candidate.flow)&&!strcmp(p[1],candidate.job)&&!strcmp(p[2],candidate.native));
    REQUIRE(!strcmp(p[5],owner));
    if(!strcmp(mode,"bridge-fails")){
        REQUIRE(!strcmp(p[6],"storage.youdub_cache_unknown")&&!p[3]&&!p[4]);
    }else{
        REQUIRE(!strcmp(p[6],"storage.youdub_cache_cleaned"));
        printf("{\"attempt\":{\"native_id\":\"%s\",\"dirs\":%s,\"bytes\":%s}}\n",p[2],p[3],p[4]);
    }
    tx.pending=strcmp(mode,"lost-owner")!=0;
    inserted.affected=tx.pending?1UL:0UL;*result=&inserted;
    return true;
}
void __wrap_vr_db_result_free(vr_db_result *result){REQUIRE(!result||result==&inserted);}
bool __wrap_vr_db_result_affected_rows(const vr_db_result *result,unsigned long *affected){
    REQUIRE(result==&inserted);*affected=result->affected;
    return true;
}
bool __wrap_vr_db_transaction_commit(vr_db_transaction *locked,vr_error *e){
    REQUIRE(locked==&tx&&tx.active&&tx.pending);
    tx.active=false;tx.pending=false;
    if(!strcmp(mode,"commit-fails")){
        vr_error_set(e,VR_ERROR_INTERNAL,"fixture commit failed");
        return false;
    }
    ++commits;pool.receipt=strcmp(mode,"bridge-fails")!=0;
    return true;
}
bool __wrap_vr_db_transaction_rollback_checked(vr_db_transaction *locked){
    REQUIRE(locked==&tx&&tx.active);tx.active=false;tx.pending=false;++rollbacks;
    return true;
}
void __wrap_vr_db_transaction_rollback(vr_db_transaction *locked){
    (void)__wrap_vr_db_transaction_rollback_checked(locked);
}

int main(int argc,char **argv){
    if(argc!=7||strlen(argv[5])!=36U)return 2;
    strcpy(candidate.native,argv[5]);
    REQUIRE(vr_terminal_youdub_identity(&candidate));
    vr_config config={.storage_root=argv[1],.youdub_runtime=argv[2],
                      .youdub_python=argv[3],.youdub_bridge=argv[4]};
    mode=argv[6];
    if(!strcmp(mode,"unconfigured"))config.youdub_bridge=NULL;
    for(unsigned i=0;i<2;i++){
        char *body=NULL;const char *detail=NULL;vr_error e;
        int status=vr_terminal_cleanup_execute(&pool,&config,NULL,&body,&detail,&e);
        printf("{\"status\":%d,\"body\":%s,\"commits\":%u,\"rollbacks\":%u}\n",
            status,body?body:"null",commits,rollbacks);
        free(body);
        /* Preserve the storage tree and retry with a usable database. */
        if(!strcmp(mode,"lost-owner")||!strcmp(mode,"commit-fails"))mode="normal";
    }
    return 0;
}
