/* Test-only no-key import persistence glue. No HTTP, model or provider.
 * Each admitted synthetic term commits separately, as original create. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/subtitle_knowledge_term.h"
#include "knowledge_import_coordinator.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <fcntl.h>
extern char **environ;
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-knowledge-import-persist-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    return true;
}
static bool exact_fixture_url(const char *url,const char *root){
    static const char prefix[]="postgresql://postgres:",suffix[]="@localhost/postgres?host=";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!hex32(p)||strncmp(p+32,suffix,sizeof(suffix)-1U))return false;
    p+=32+sizeof(suffix)-1U;
    char path[256];size_t n=0;
    for(size_t i=0;root[i];i++){
        if(root[i]=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else{if(n+1U>=sizeof(path))return false;path[n++]=root[i];}
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
/* libpq environment may alter an otherwise explicit URI (PGHOSTADDR,
 * PGPORT, service and related defaults). Reject all PG* before DB open. */
static bool clean_pg_env(void){
    for(char **e=environ;e&&*e;e++)if(!strncmp(*e,"PG",2))return false;
    return true;
}
static bool private_socket(const char *root){
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;
    int pg=openat(fd,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;bool ok=pg>=0&&!fstatat(pg,".s.PGSQL.5432",&st,AT_SYMLINK_NOFOLLOW)&&S_ISSOCK(st.st_mode);
    if(pg>=0)close(pg);
    close(fd);return ok;
}
static bool private_net(void){
    struct ifaddrs *head=NULL;if(getifaddrs(&head))return false;bool ok=head!=NULL;
    for(struct ifaddrs *i=head;i;i=i->ifa_next)if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
typedef struct {
    vr_db_pool *db;
    atomic_bool cancelled;
    char id[37];
} persist_context;

static vr_import_row_result ordinary(const char *detail){
    return (vr_import_row_result){VR_IMPORT_ROW_ERROR,detail,strlen(detail)};
}
static vr_import_row_result persist(void *context,const char *raw,size_t length){
    persist_context *ctx=context;
    vr_import_row_result outcome={VR_IMPORT_ROW_ABORT,NULL,0U};
    vr_knowledge_term_row row={0};vr_error error;const char *detail=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *result=NULL;char *domain=NULL;
    ctx->id[0]='\0';
    int code=vr_knowledge_term_prepare(raw,length,&row,&detail,&error);
    /* Earlier preparation already proved schema/semantics. If strict
     * persistence qualification disagrees, abort instead of fabricating
     * a Rust row error. Gate is checked by the shared prepare each time. */
    if(code==409&&detail){outcome=ordinary(detail);goto done;}
    if(code!=200)goto done;
    int64_t now=vr_knowledge_term_now_ms();
    if(now<0||now>INT64_MAX-30000)goto done;
    int64_t deadline=now+30000;
    if(!vr_db_transaction_begin(ctx->db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&result,&error))goto done;
    vr_db_result_free(result);result=NULL;
    /* SQL proves and locks only the fixture's empty-key OpenAI config.
     * No key/endpoint is returned and no inference request can be made. */
    if(vr_knowledge_no_key_config(tx,&domain,&error)!=200)goto done;
    if(strcmp(row.kind,"term")){
        outcome=ordinary("stage is not available: OpenAI embedding API key is not set");
        goto done;
    }
    if(vr_knowledge_term_write_no_vector(tx,&row,VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE,
            &ctx->cancelled,deadline,ctx->id,&error)!=200||
       !vr_knowledge_term_active(&ctx->cancelled,deadline)||
       getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL)goto done;
    /* A false commit is not a known ordinary row error; abort receipt.
     * Prior successful rows were individually committed and survive. */
    bool committed=vr_db_transaction_commit(tx,&error);tx=NULL;
    if(committed)outcome=(vr_import_row_result){VR_IMPORT_ROW_OK,ctx->id,36U};
done:
    vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
    vr_knowledge_term_row_clear(&row);free(domain);return outcome;
}
int main(int argc,char **argv){
    const char *url=getenv("VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_DATABASE_URL"),*root=getenv("VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_ROOT"),*marker=getenv("VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;
    if(argc!=4||!fixture_root(root)||strlen(argv[2])>40U||strlen(argv[3])>200U||
       lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32||!hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||!private_net()||!private_socket(root)||
       getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL||!vr_db_pool_open(url,1,3,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM knowledge_import_persist_fixture_marker WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!guard){vr_db_pool_close(db);return 2;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        puts("{\"status\":409,\"body\":null}");vr_db_pool_close(db);return 0;
    }
    size_t cap=32U*1024U*1024U;
    char *raw=malloc(cap+1U);
    if(!raw){vr_db_pool_close(db);return 2;}
    size_t n=fread(raw,1U,cap+1U,stdin);
    if(ferror(stdin)||n>cap){free(raw);vr_db_pool_close(db);return 2;}
    persist_context ctx={.db=db,.cancelled=ATOMIC_VAR_INIT(false)};
    char *receipt=NULL;const char *detail=NULL;
    int status=vr_test_import_coordinate(argv[1],raw,n,argv[2],strlen(argv[2]),argv[3],strlen(argv[3]),
        &ctx.cancelled,NULL,NULL,persist,&ctx,&receipt,&detail);
    if(status==200&&receipt)printf("{\"status\":200,\"body\":%s}\n",receipt);
    else printf("{\"status\":%d,\"body\":null}\n",status);
    free(raw);free(receipt);vr_db_pool_close(db);return 0;
}
