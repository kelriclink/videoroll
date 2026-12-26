#define _POSIX_C_SOURCE 200809L
#include "../../services/sau_h1_import.h"
#include "sau_import_owned_queries.h"
#include <libpq-fe.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <ifaddrs.h>
#include <stddef.h>
#include "videoroll/crypto.h"
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#define RESPONSE_MAX (256U*1024U)
extern char **environ;
typedef struct {
    int root_fd,pg_fd;
    const char *root;
    char marker[33],pg_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    struct stat root_stat,pg_stat,socket_stat;
} fixture;
static bool same_inode(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
       a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool fixture_current(const fixture *f){
    struct stat a,b,c,d,e;
    return f->root_fd>=0&&f->pg_fd>=0&&!lstat(f->root,&a)&&!fstat(f->root_fd,&b)&&
       !fstatat(f->root_fd,"pg",&c,AT_SYMLINK_NOFOLLOW)&&!fstat(f->pg_fd,&d)&&
       !fstatat(f->pg_fd,".s.PGSQL.5432",&e,AT_SYMLINK_NOFOLLOW)&&
       same_inode(&a,&f->root_stat)&&same_inode(&b,&f->root_stat)&&
       same_inode(&c,&f->pg_stat)&&same_inode(&d,&f->pg_stat)&&
       same_inode(&e,&f->socket_stat);
}
static bool lowercase_hex32(const char *p){
    if(!p)return false;
    for(size_t i=0;i<32U;i++)if(!p[i]||!strchr("0123456789abcdef",p[i]))return false;
    return true;
}
static bool fixture_net(void){
    struct ifaddrs *head=NULL;
    if(getifaddrs(&head))return false;
    bool ok=head!=NULL;
    for(struct ifaddrs *i=head;i;i=i->ifa_next)
        if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
static bool fixture_url(const char *url,const char *root){
    static const char prefix[]="postgresql://postgres:",suffix[]="@localhost/postgres?host=";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!lowercase_hex32(p)||strncmp(p+32,suffix,sizeof(suffix)-1U))return false;
    p+=32+sizeof(suffix)-1U;
    char path[256];size_t n=0;
    for(size_t i=0;root[i];i++){
        if(root[i]=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else{if(n+1U>=sizeof(path))return false;path[n++]=root[i];}
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
static bool fixture_open(fixture *f,const char *root,const char *marker,const char *url){
    static const char prefix[]="/tmp/vr-sau-intake-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||!marker||strlen(marker)!=32U||
       !lowercase_hex32(marker))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    for(char **e=environ;e&&*e;e++)if(!strncmp(*e,"PG",2))return false;
    if(!fixture_url(url,root)||!fixture_net())return false;
    f->root=root;memcpy(f->marker,marker,33U);
    int k=snprintf(f->pg_path,sizeof(f->pg_path),"%s/pg",root);
    int l=snprintf(f->socket_path,sizeof(f->socket_path),"%s/pg/.s.PGSQL.5432",root);
    if(k<0||(size_t)k>=sizeof(f->pg_path)||l<0||(size_t)l>=sizeof(f->socket_path))return false;
    f->root_fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(f->root_fd<0||fstat(f->root_fd,&f->root_stat)||!S_ISDIR(f->root_stat.st_mode)||
       f->root_stat.st_uid!=geteuid()||(f->root_stat.st_mode&077U))return false;
    f->pg_fd=openat(f->root_fd,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    return f->pg_fd>=0&&!fstat(f->pg_fd,&f->pg_stat)&&S_ISDIR(f->pg_stat.st_mode)&&
       !fstatat(f->pg_fd,".s.PGSQL.5432",&f->socket_stat,AT_SYMLINK_NOFOLLOW)&&
       S_ISSOCK(f->socket_stat.st_mode)&&fixture_current(f);
}
static bool fixture_connection(const fixture *f,PGconn *db){
    struct sockaddr_un addr={0};
    socklen_t len=sizeof(addr);
    int fd=PQsocket(db);
    if(!fixture_current(f)||fd<0||!PQhost(db)||strcmp(PQhost(db),f->pg_path)||
       !PQport(db)||strcmp(PQport(db),"5432")||!PQdb(db)||strcmp(PQdb(db),"postgres")||
       !PQuser(db)||strcmp(PQuser(db),"postgres")||getpeername(fd,(struct sockaddr *)&addr,&len)||
       addr.sun_family!=AF_UNIX||len<=offsetof(struct sockaddr_un,sun_path)||len>sizeof(addr))return false;
    size_t n=(size_t)len-offsetof(struct sockaddr_un,sun_path);
    /* Linux can report the bound server-side name across the fixture's
     * single bind mount rather than the client's path. Both are fixed
     * spellings of the pinned synthetic socket; the marker is still
     * validated in this connected session before any account SQL. */
    return memchr(addr.sun_path,0,n)&&(!strcmp(addr.sun_path,f->socket_path)||
       !strcmp(addr.sun_path,"/var/run/postgresql/.s.PGSQL.5432"));
}

struct vr_sau_owned_db { PGconn *connection; bool attempted; fixture owner; };
typedef struct {
    vr_sau_owned_db *db; int64_t deadline;
    const atomic_bool *cancel,*stopping;
} vr_sau_wire;
static void drop_notice(void *arg,const char *m){(void)arg;(void)m;}
vr_sau_owned_db *vr_sau_owned_db_open(const char *url,const char *root,const char *marker,vr_error *e){
    if(!url||!*url)return NULL;
    const char *keys[]={"dbname","connect_timeout","application_name",NULL};
    const char *vals[]={url,"10","videoroll-c-sau-owned-import",NULL};
    vr_sau_owned_db *db=calloc(1,sizeof(*db));
    if(db){
        db->owner.root_fd=db->owner.pg_fd=-1;
        if(fixture_open(&db->owner,root,marker,url))
            db->connection=PQconnectdbParams(keys,vals,1);
    }
    if(!db||!db->connection||PQstatus(db->connection)!=CONNECTION_OK||!fixture_connection(&db->owner,db->connection)||
       PQtransactionStatus(db->connection)!=PQTRANS_IDLE||PQsetnonblocking(db->connection,1)!=0){
        vr_sau_owned_db_close(db);vr_error_set(e,VR_ERROR_UNAVAILABLE,"SAU database startup unavailable");return NULL;
    }
    (void)PQsetNoticeProcessor(db->connection,drop_notice,NULL);
    return db;
}
bool vr_sau_owned_db_close(vr_sau_owned_db *db){
    if(!db)return true;
    if(db->connection){int fd=PQsocket(db->connection);if(fd>=0)(void)shutdown(fd,SHUT_RDWR);PQfinish(db->connection);}
    bool ok=true;
    if(db->owner.pg_fd>=0&&close(db->owner.pg_fd))ok=false;
    if(db->owner.root_fd>=0&&close(db->owner.root_fd))ok=false;
    vr_crypto_clear(db->owner.marker,sizeof(db->owner.marker));free(db);
    return ok;
}
static int64_t rec_now(void){
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)!=0)return -1;
    return (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
}
static bool rec_live(const vr_sau_wire *r){
    int64_t now=rec_now();
    return now>=0&&now<r->deadline&&(!r->cancel||!atomic_load(r->cancel))&&
        (!r->stopping||!atomic_load(r->stopping));
}
static void rec_fail(vr_error *e){
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"bounded SAU import unavailable");
}
static void rec_release(vr_sau_wire *r,bool discard){
    (void)discard;
    if(!r->db||!r->db->connection)return;
    PGconn *c=r->db->connection;r->db->connection=NULL;
    int fd=PQsocket(c);if(fd>=0)(void)shutdown(fd,SHUT_RDWR);
    PQfinish(c);
}
static bool rec_poll(vr_sau_wire *r,PGconn *c,short events,short *observed){
    while(rec_live(r)){
        int64_t now=rec_now();
        if(now<0||now>=r->deadline)return false;
        int64_t remain=r->deadline-now; /* both operands nonnegative */
        int wait=remain>20?20:(int)remain;
        struct pollfd p={.fd=PQsocket(c),.events=events};
        if(p.fd<0)return false;
        int n=poll(&p,1,wait);
        if(n<0){if(errno==EINTR)continue;return false;}
        if(!n)continue;
        if(p.revents&(POLLERR|POLLHUP|POLLNVAL))return false;
        if(p.revents&events){*observed=p.revents;return rec_live(r);}
    }
    return false;
}
static bool rec_wire(vr_sau_wire *r,const char *sql,int n,const char *const values[],
    ExecStatusType expected,const char *tag,PGresult **out,vr_error *e){
    PGresult *reply=NULL;
    if(!r->db||!rec_live(r))goto failure;
    PGconn *c=r->db->connection;
    if(!c||PQstatus(c)!=CONNECTION_OK||!fixture_connection(&r->db->owner,c)||PQisnonblocking(c)!=1||
       !PQsendQueryParams(c,sql,n,NULL,values,NULL,NULL,0))goto failure;
    for(;;){
        if(!rec_live(r))goto failure;
        int pending=PQflush(c);
        if(pending<0)goto failure;
        if(!pending)break;
        short got=0;
        if(!rec_poll(r,c,POLLOUT|POLLIN,&got))goto failure;
        if((got&POLLIN)&&!PQconsumeInput(c))goto failure;
    }
    for(;;){
        if(!rec_live(r)||PQstatus(c)!=CONNECTION_OK)goto failure;
        if(PQisBusy(c)){
            short got=0;
            if(!rec_poll(r,c,POLLIN,&got)||!PQconsumeInput(c))goto failure;
            continue;
        }
        PGresult *next=PQgetResult(c);
        if(!next)break;
        if(reply||PQresultStatus(next)!=expected||
           (tag&&strcmp(PQcmdStatus(next),tag)!=0)){
            PQclear(next);goto failure;
        }
        reply=next;
    }
    if(!reply||!rec_live(r)||PQstatus(c)!=CONNECTION_OK||!fixture_connection(&r->db->owner,c))goto failure;
    *out=reply;
    return true;
failure:
    if(reply)PQclear(reply);
    rec_release(r,true);rec_fail(e);return false;
}
static bool rec_command(vr_sau_wire *r,const char *sql,const char *tag,vr_error *e){
    PGresult *reply=NULL;
    if(!rec_wire(r,sql,0,NULL,PGRES_COMMAND_OK,tag,&reply,e))return false;
    PQclear(reply);return true;
}
static bool rec_cell(PGresult *r,int col,const char *s){
    return PQntuples(r)==1&&col<PQnfields(r)&&!PQgetisnull(r,0,col)&&
        (size_t)PQgetlength(r,0,col)==strlen(s)&&!memcmp(PQgetvalue(r,0,col),s,strlen(s));
}
static bool rec_shape(PGresult *r,int cols,bool optional){
    if(PQnfields(r)!=cols||PQntuples(r)>1||(!optional&&PQntuples(r)!=1))return false;
    size_t total=0;
    for(int i=0;i<PQntuples(r);++i)for(int j=0;j<cols;++j){
        int n=PQgetlength(r,i,j);
        if(n<0||(size_t)n>4194304U-total)return false;
        total+=(size_t)n;
    }
    return true;
}
typedef enum {
    SI_LOCK, SI_LOGGING_IN, SI_INSERT, SI_ROW, SI_BUSY_LOGIN, SI_BUSY_PUBLISH,
    SI_PENDING, SI_SUPERSEDE, SI_ROTATE, SI_ENQUEUE, SI_RECEIPT
} sau_op;
static bool sau_sql(vr_sau_wire *s,sau_op id,const char *const v[],PGresult **out,vr_error *e){
    const char *sql=NULL;
    int n=0,cols=0;bool optional=false;
    ExecStatusType expected=PGRES_TUPLES_OK;
    switch(id){
    case SI_LOCK:sql=SAU_OWNED_LOCK;n=1;cols=1;break;
    case SI_LOGGING_IN:sql=SAU_OWNED_LOGGING_IN;n=2;cols=1;break;
    case SI_INSERT:sql=SAU_OWNED_INSERT;n=2;expected=PGRES_COMMAND_OK;break;
    case SI_ROW:sql=SAU_OWNED_ROW;n=3;cols=4;break;
    case SI_BUSY_LOGIN:sql=SAU_OWNED_BUSY_LOGIN;n=1;cols=1;break;
    case SI_BUSY_PUBLISH:sql=SAU_OWNED_BUSY_PUBLISH;n=1;cols=1;break;
    case SI_PENDING:sql=SAU_OWNED_PENDING;n=1;cols=1;optional=true;break;
    case SI_SUPERSEDE:sql=SAU_OWNED_SUPERSEDE;n=1;expected=PGRES_COMMAND_OK;break;
    case SI_ROTATE:sql=SAU_OWNED_ROTATE;n=2;expected=PGRES_COMMAND_OK;break;
    case SI_ENQUEUE:sql=SAU_OWNED_ENQUEUE;n=1;cols=1;break;
    case SI_RECEIPT:sql="SELECT result FROM (" SAU_OWNED_RECEIPT ") q(result) "
        "WHERE pg_catalog.octet_length(result)<=262144";n=2;cols=1;break;
    }
    if(*out){PQclear(*out);*out=NULL;}
    if(!sql||!rec_wire(s,sql,n,v,expected,NULL,out,e))return false;
    bool ok=PQtransactionStatus(s->db->connection)==PQTRANS_INTRANS;
    if(expected==PGRES_TUPLES_OK)ok=ok&&rec_shape(*out,cols,optional);
    else{
        const char *tag=PQcmdStatus(*out);
        if(id==SI_INSERT)ok=ok&&(!strcmp(tag,"INSERT 0 0")||!strcmp(tag,"INSERT 0 1"));
        else if(id==SI_ROTATE)ok=ok&&!strcmp(tag,"UPDATE 1");
        else ok=ok&&!strncmp(tag,"UPDATE ",7U)&&tag[7]&&strspn(tag+7,"0123456789")==strlen(tag+7);
    }
    return ok;
}
static int sau_flag(PGresult *r,int col){
    return rec_cell(r,col,"t")?1:rec_cell(r,col,"f")?0:-1;
}
static bool sau_text(PGresult *r,int col,char *out,size_t cap){
    if(PQntuples(r)!=1||PQgetisnull(r,0,col))return false;
    int n=PQgetlength(r,0,col);
    if(n<=0||(size_t)n>=cap||memchr(PQgetvalue(r,0,col),0,(size_t)n))return false;
    memcpy(out,PQgetvalue(r,0,col),(size_t)n);out[n]=0;return true;
}
static bool sau_uuid(PGresult *r,char out[37]){
    if(!sau_text(r,0,out,37U)||strlen(out)!=36U)return false;
    for(size_t i=0;i<36U;++i){
        if(i==8U||i==13U||i==18U||i==23U){if(out[i]!='-')return false;}
        else if(!strchr("0123456789abcdef",out[i]))return false;
    }
    return true;
}
static int sau_pending(vr_sau_wire *s,const char *id,PGresult **r,char op[37],vr_error *e){
    if(!sau_sql(s,SI_PENDING,&id,r,e))return -1;
    return !PQntuples(*r)?0:sau_uuid(*r,op)?1:-1;
}
/* This exact connection is retired even after positive ACK. The callback
 * drops unsolicited server notices (libpq default writes them to stderr).
 * It does not claim to control server/extension telemetry or libpq copies. */
static void sau_drop_notice(void *arg,const char *message){(void)arg;(void)message;}
static bool sau_parameter(const char *p,const char *name,const char *secret){
    if(!p||!name||!secret||
       (strcmp(p,"douyin")&&strcmp(p,"xiaohongshu")&&strcmp(p,"kuaishou")))return false;
    size_t n=strnlen(name,65U);
    if(!n||n>64U||!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789",name[0])||
       strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")!=n)return false;
    /* Canonicalization is the private service's obligation; this bound
     * permits escaped canonical strings without accepting unbounded input. */
    return !strncmp(secret,"dbplain:v1:",11U)&&strnlen(secret,2U*1024U*1024U+12U)<2U*1024U*1024U+12U;
}
vr_sau_db_outcome vr_sau_db_import_owned(vr_sau_owned_db *db,const char *p,const char *name,
    const char *secret,int64_t deadline,const atomic_bool *cancel,const atomic_bool *stopping,
    char **body,vr_error *e){
    if(!e)return VR_SAU_DB_HELD;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"bounded SAU import not qualified");
    if(!db||!db->connection||db->attempted||!body||*body||!cancel||!stopping||
       !sau_parameter(p,name,secret))return VR_SAU_DB_HELD;
    vr_sau_wire s={.db=db,.deadline=deadline,.cancel=cancel,.stopping=stopping};
    if(!rec_live(&s))return VR_SAU_DB_HELD;
    db->attempted=true;
    vr_sau_db_outcome outcome=VR_SAU_DB_HELD,busy=VR_SAU_DB_HELD;
    PGresult *r=NULL;char *receipt=NULL;char id[37],op[37],state[64],key[112];
    PGconn *c=db->connection;
    int fd=PQsocket(c),flags=fd<0?-1:fcntl(fd,F_GETFL);
    if(flags<0||!(flags&O_NONBLOCK)||PQstatus(c)!=CONNECTION_OK||PQtransactionStatus(c)!=PQTRANS_IDLE||
       PQsetnonblocking(c,1)!=0||PQisBusy(c))goto done;
    if((r=PQgetResult(c)))goto done;
    (void)PQsetNoticeProcessor(c,sau_drop_notice,NULL);
    if(!rec_command(&s,"BEGIN ISOLATION LEVEL READ COMMITTED READ WRITE","BEGIN",e)||
       !rec_command(&s,"SET LOCAL search_path TO pg_catalog, pg_temp","SET",e)||
       !rec_command(&s,"SET LOCAL statement_timeout='3000ms'","SET",e)||
       !rec_command(&s,"SET LOCAL log_parameter_max_length=0","SET",e)||
       !rec_command(&s,"SET LOCAL log_parameter_max_length_on_error=0","SET",e))goto done;
    if(PQtransactionStatus(c)!=PQTRANS_INTRANS||
       strcmp(PQparameterStatus(c,"server_encoding")?PQparameterStatus(c,"server_encoding"):"","UTF8")||
       strcmp(PQparameterStatus(c,"client_encoding")?PQparameterStatus(c,"client_encoding"):"","UTF8"))goto done;
    /* The marker belongs to this exact connected session and transaction.
     * Lock it before any account or queue SQL; an unrelated prior pool
     * check cannot authorize a credential mutation. */
    const char *marker=db->owner.marker;
    if(!rec_wire(&s,"SELECT 1::text FROM public.sau_import_fixture_marker"
       " WHERE marker COLLATE pg_catalog.\"C\"=$1::text COLLATE pg_catalog.\"C\" FOR SHARE",
       1,&marker,PGRES_TUPLES_OK,NULL,&r,e)||
       !rec_shape(r,1,false)||!rec_cell(r,0,"1")||
       PQtransactionStatus(c)!=PQTRANS_INTRANS||!fixture_connection(&db->owner,c))goto done;
    PQclear(r);r=NULL;
    int k=snprintf(key,sizeof(key),"videoroll:sau-account:%s:%s",p,name);
    if(k<0||(size_t)k>=sizeof(key)||!sau_sql(&s,SI_LOCK,(const char *const[]){key},&r,e)||
       !sau_sql(&s,SI_LOGGING_IN,(const char *const[]){p,name},&r,e))goto done;
    int b=sau_flag(r,0);
    if(b<0)goto done;
    if(b){busy=VR_SAU_DB_BUSY_LOGIN_ACK;goto rollback;}
    if(!sau_sql(&s,SI_INSERT,(const char *const[]){p,name},&r,e)||
       !sau_sql(&s,SI_ROW,(const char *const[]){p,name,secret},&r,e)||
       !sau_uuid(r,id)||!sau_text(r,1,state,sizeof(state)))goto done;
    int a=sau_flag(r,2),same=sau_flag(r,3);
    if(a<0||same<0||!sau_sql(&s,SI_BUSY_LOGIN,(const char *const[]){id},&r,e))goto done;
    b=sau_flag(r,0);if(b<0)goto done;
    if(b){busy=VR_SAU_DB_BUSY_LOGIN_ACK;goto rollback;}
    if(!sau_sql(&s,SI_BUSY_PUBLISH,(const char *const[]){id},&r,e))goto done;
    b=sau_flag(r,0);if(b<0)goto done;
    if(b||!strcmp(state,"checking")){busy=VR_SAU_DB_BUSY_JOB_ACK;goto rollback;}
    if(a&&same&&!strcmp(state,"queued")){
        int found=sau_pending(&s,id,&r,op,e);
        if(found<0)goto done;
        if(found)goto response;
    }
    if(!sau_sql(&s,SI_SUPERSEDE,(const char *const[]){id},&r,e)||
       !sau_sql(&s,SI_ROTATE,(const char *const[]){id,secret},&r,e))goto done;
    int found=sau_pending(&s,id,&r,op,e);
    if(found<0)goto done;
    if(!found&&(!sau_sql(&s,SI_ENQUEUE,(const char *const[]){id},&r,e)||!sau_uuid(r,op)))goto done;
response:
    if(!sau_sql(&s,SI_RECEIPT,(const char *const[]){id,op},&r,e)||PQgetisnull(r,0,0))goto done;
    int n=PQgetlength(r,0,0);
    if(n<=0||(size_t)n>RESPONSE_MAX||memchr(PQgetvalue(r,0,0),0,(size_t)n))goto done;
    receipt=strdup(PQgetvalue(r,0,0));if(!receipt||!rec_live(&s))goto done;
    PQclear(r);r=NULL;
    /* Once COMMIT may have been submitted, there is no rollback or retry.
     * An interrupted result read is unknown even if the server committed. */
    outcome=VR_SAU_DB_COMMIT_UNKNOWN;
    if(!rec_command(&s,"COMMIT","COMMIT",e))goto done;
    outcome=VR_SAU_DB_COMMITTED_HELD;
    if(PQtransactionStatus(c)!=PQTRANS_IDLE)goto done;
    rec_release(&s,true);
    if(!rec_live(&s))goto done;
    *body=receipt;receipt=NULL;outcome=VR_SAU_DB_COMMITTED;
    goto done;
rollback:
    PQclear(r);r=NULL;
    if(rec_command(&s,"ROLLBACK","ROLLBACK",e)&&PQtransactionStatus(c)==PQTRANS_IDLE){
        rec_release(&s,true);
        if(rec_live(&s))outcome=busy;
    }
done:
    if(r)PQclear(r);
    if(s.db)rec_release(&s,true);
    if(receipt){
        size_t len=strlen(receipt);volatile char *wipe=receipt;
        for(size_t i=0;i<len;++i)wipe[i]=0;
        free(receipt);
    }
    if(outcome==VR_SAU_DB_COMMITTED||outcome==VR_SAU_DB_BUSY_LOGIN_ACK||outcome==VR_SAU_DB_BUSY_JOB_ACK)
        vr_error_clear(e);
    else vr_error_set(e,VR_ERROR_UNAVAILABLE,"bounded SAU import held");
    return outcome;
}
