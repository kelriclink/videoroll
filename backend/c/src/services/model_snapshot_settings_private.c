/* Private immutable snapshot settings owner. A dedicated libpq connection
 * carries only the fixed read-only generation query; never a shared pool or
 * raw proxy/credential read. Any transport/ACK uncertainty retires it. */
#define _GNU_SOURCE
#include "model_snapshot_settings_private.h"
#include <libpq-fe.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
struct vr_snapshot_settings_owner {PGconn *connection;
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    bool embedding_fixture;
    char fixture_socket[sizeof(((struct sockaddr_un *)0)->sun_path)];
    struct stat socket_stamp,client_stamp;
    int client_fd;
    struct ucred peer;
#endif
};
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-16)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool live(int64_t deadline,const atomic_bool *cancel){
    int64_t now=now_ms();return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static void discard(vr_snapshot_settings_owner *owner){
    if(!owner||!owner->connection)return;
    PGconn *c=owner->connection;owner->connection=NULL;
    int fd=PQsocket(c);if(fd>=0)(void)shutdown(fd,SHUT_RDWR);
    PQfinish(c);
}
static void drop_notice(void *context,const char *message){(void)context;(void)message;}
vr_snapshot_settings_owner *vr_snapshot_settings_open(const char *url,vr_error *e){
    if(!url||!*url)return NULL;
    const char *keys[]={"dbname","connect_timeout","application_name",NULL};
    const char *values[]={url,"10","videoroll-c-whisper-snapshot-settings",NULL};
    vr_snapshot_settings_owner *owner=calloc(1,sizeof(*owner));
    if(owner)owner->connection=PQconnectdbParams(keys,values,1);
    if(!owner||!owner->connection||PQstatus(owner->connection)!=CONNECTION_OK||
       PQtransactionStatus(owner->connection)!=PQTRANS_IDLE||PQsetnonblocking(owner->connection,1)){
        vr_snapshot_settings_close(owner);vr_error_set(e,VR_ERROR_UNAVAILABLE,"Whisper settings startup unavailable");return NULL;
    }
    (void)PQsetNoticeProcessor(owner->connection,drop_notice,NULL);return owner;
}
void vr_snapshot_settings_close(vr_snapshot_settings_owner *owner){discard(owner);free(owner);}
static bool observed(PGconn *c,short events,int64_t deadline,const atomic_bool *cancel,short *got){
    while(live(deadline,cancel)){
        int fd=PQsocket(c);int64_t now=now_ms();
        if(fd<0||now<0||now>=deadline)return false;
        int64_t remain=deadline-now;int wait=remain>20?20:(int)remain;
        struct pollfd p={.fd=fd,.events=events};int rc=poll(&p,1,wait);
        if(rc<0&&errno==EINTR)continue;
        if(rc<0||(rc>0&&(p.revents&(POLLERR|POLLHUP|POLLNVAL))))return false;
        if(rc>0&&(p.revents&events)){*got=p.revents;return live(deadline,cancel);}
    }
    return false;
}
/* Exactly one result and then actual ReadyForQuery; no unacknowledged or
 * unexpected result is classified as a committed generation value. */
static bool query(vr_snapshot_settings_owner *o,const char *sql,ExecStatusType kind,
        const char *tag,int64_t deadline,const atomic_bool *cancel,PGresult **out){
    PGresult *r=NULL;
    PGconn *c=o?o->connection:NULL;
    if(!c||!live(deadline,cancel)||PQstatus(c)!=CONNECTION_OK||PQisnonblocking(c)!=1||
       !PQsendQueryParams(c,sql,0,NULL,NULL,NULL,NULL,0))goto failed;
    for(;;){
        if(!live(deadline,cancel))goto failed;
        int n=PQflush(c);if(n<0)goto failed;if(!n)break;
        short got=0;if(!observed(c,POLLIN|POLLOUT,deadline,cancel,&got)||((got&POLLIN)&&!PQconsumeInput(c)))goto failed;
    }
    for(;;){
        if(!live(deadline,cancel)||PQstatus(c)!=CONNECTION_OK)goto failed;
        if(PQisBusy(c)){
            short got=0;if(!observed(c,POLLIN,deadline,cancel,&got)||!PQconsumeInput(c))goto failed;
            continue;
        }
        PGresult *next=PQgetResult(c);if(!next)break;
        if(r||PQresultStatus(next)!=kind||(tag&&strcmp(PQcmdStatus(next),tag))){PQclear(next);goto failed;}
        r=next;
    }
    if(!r||!live(deadline,cancel)||PQstatus(c)!=CONNECTION_OK)goto failed;
    *out=r;return true;
failed:
    if(r)PQclear(r);discard(o);return false;
}
static bool command(vr_snapshot_settings_owner *o,const char *sql,const char *tag,
    int64_t deadline,const atomic_bool *cancel){
    PGresult *r=NULL;bool ok=query(o,sql,PGRES_COMMAND_OK,tag,deadline,cancel,&r);
    if(r)PQclear(r);return ok;
}
static const char generation_sql[]=
        "WITH r AS MATERIALIZED (SELECT value_json,version,updated_at FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='subtitle.asr'),"
        " s AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM r),'null'::pg_catalog.jsonb) AS v,"
        " EXISTS(SELECT 1 FROM r) AS present,(SELECT version FROM r) AS version,(SELECT updated_at FROM r) AS updated_at)"
        " SELECT CASE WHEN pg_catalog.current_setting('server_encoding')<>'UTF8' OR pg_catalog.current_setting('client_encoding')<>'UTF8' THEN NULL"
        " WHEN pg_catalog.octet_length(v::pg_catalog.text)>4194304 THEN NULL"
        " WHEN pg_catalog.jsonb_path_exists(v,'lax $.**.\"$serde_json::private::RawValue\"') THEN NULL"
        " WHEN pg_catalog.jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR pg_catalog.jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL"
        " WHEN present AND (version IS NULL OR updated_at IS NULL OR NOT pg_catalog.isfinite(updated_at)) THEN NULL"
        " WHEN pg_catalog.jsonb_typeof(v->'model_download_proxy') IN ('object','array') THEN NULL"
        " WHEN pg_catalog.jsonb_typeof(v->'model_download_proxy')='string' AND"
        " (pg_catalog.octet_length(v->>'model_download_proxy')>32768 OR pg_catalog.octet_length(pg_catalog.translate(v->>'model_download_proxy',"
        " pg_catalog.chr(9)||pg_catalog.chr(10)||pg_catalog.chr(11)||pg_catalog.chr(12)||pg_catalog.chr(13)||pg_catalog.chr(32)||pg_catalog.chr(133)||pg_catalog.chr(160)||pg_catalog.chr(5760)||"
        " pg_catalog.chr(8192)||pg_catalog.chr(8193)||pg_catalog.chr(8194)||pg_catalog.chr(8195)||pg_catalog.chr(8196)||pg_catalog.chr(8197)||pg_catalog.chr(8198)||pg_catalog.chr(8199)||"
        " pg_catalog.chr(8200)||pg_catalog.chr(8201)||pg_catalog.chr(8202)||pg_catalog.chr(8232)||pg_catalog.chr(8233)||pg_catalog.chr(8239)||pg_catalog.chr(8287)||pg_catalog.chr(12288),''))<>0) THEN NULL"
        " ELSE pg_catalog.encode(pg_catalog.sha256(pg_catalog.convert_to(pg_catalog.jsonb_build_array(present,version,updated_at AT TIME ZONE 'UTC',v)::pg_catalog.text,'UTF8')),'hex') END FROM s";
/* SQL NULL is a known held setting (proxy/unsupported value), not an empty
 * proxy or permission. Only bounded exact lower-case digest crosses DB. */
bool vr_snapshot_settings_generation(vr_snapshot_settings_owner *o,int64_t deadline,
    const atomic_bool *cancel,char out[65],bool *uncertain){
    if(!uncertain||!out)return false;
    *uncertain=false;out[0]=0;
    if(!o||!o->connection||!live(deadline,cancel))return false;
    PGconn *c=o->connection;int fd=PQsocket(c),flags=fd<0?-1:fcntl(fd,F_GETFL);
    int64_t now=now_ms();if(now<0)return false;
    /* Each full settings transaction has at most 5s; retain the overall
     * operation absolute deadline. No per-query deadline resets. */
    if(deadline>now+5000)deadline=now+5000;
    PGresult *r=NULL;bool have=false;
    if(flags<0||!(flags&O_NONBLOCK)||PQstatus(c)!=CONNECTION_OK||PQtransactionStatus(c)!=PQTRANS_IDLE||
       PQisBusy(c)||(r=PQgetResult(c)))goto held;
    if(!command(o,"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY","BEGIN",deadline,cancel)||
       !command(o,"SET LOCAL statement_timeout='3000ms'","SET",deadline,cancel)||
       !command(o,"SET LOCAL search_path=pg_catalog,pg_temp","SET",deadline,cancel)||
       PQtransactionStatus(c)!=PQTRANS_INTRANS||
       !query(o,generation_sql,PGRES_TUPLES_OK,NULL,deadline,cancel,&r)||
       PQtransactionStatus(c)!=PQTRANS_INTRANS||PQntuples(r)!=1||PQnfields(r)!=1)goto held;
    if(!PQgetisnull(r,0,0)){
        if(PQgetlength(r,0,0)!=64)goto held;
        const char *value=PQgetvalue(r,0,0);
        if(!value)goto held;
        for(size_t i=0;i<64U;++i)if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))goto held;
        memcpy(out,value,64U);out[64]=0;have=true;
    }
    PQclear(r);r=NULL;
    if(!command(o,"COMMIT","COMMIT",deadline,cancel)||PQtransactionStatus(c)!=PQTRANS_IDLE)goto held;
    return have&&live(deadline,cancel);
held:
    if(r)PQclear(r);discard(o);*uncertain=true;out[0]=0;return false;
}

#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
#include "videoroll/management.h"
extern char **environ;
/* No libpq environment defaults (PGHOSTADDR/PGSERVICE/
 * PGSERVICEFILE/PGPASSFILE, et al.) can select or authenticate another
 * peer. No process-global environment edits. */
static bool no_pg_environment(void){
    if(!environ)return false;
    for(char **e=environ;*e;++e)if((*e)[0]=='P'&&(*e)[1]=='G')return false;
    return true;
}
static bool same_socket(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&S_ISSOCK(a->st_mode);
}
static bool fixture_peer(vr_snapshot_settings_owner *o,bool first){
    if(!o||!o->embedding_fixture||!o->connection||!no_pg_environment())return false;
    int fd=PQsocket(o->connection);struct sockaddr_un address={0};socklen_t n=sizeof(address);
    struct stat named,client;struct ucred cred={0};socklen_t cn=sizeof(cred);
    if(fd<0||getpeername(fd,(struct sockaddr *)&address,&n)||address.sun_family!=AF_UNIX||
       n!=offsetof(struct sockaddr_un,sun_path)+strlen(o->fixture_socket)+1U||
       strcmp(address.sun_path,o->fixture_socket)||lstat(o->fixture_socket,&named)||
       !same_socket(&named,&o->socket_stamp)||fstat(fd,&client)||!S_ISSOCK(client.st_mode)||
       getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&cn)||cn!=sizeof(cred)||cred.pid<=0||
       !cred.uid||cred.uid!=named.st_uid)return false;
    if(first){o->client_stamp=client;o->client_fd=fd;o->peer=cred;return true;}
    return fd==o->client_fd&&same_socket(&client,&o->client_stamp)&&cred.pid==o->peer.pid&&
        cred.uid==o->peer.uid&&cred.gid==o->peer.gid;
}
vr_snapshot_settings_owner *vr_snapshot_settings_embedding_open(const char *url,const char *root,vr_error *e){
    static const char prefix[]="/tmp/vr-embedding-delete-fixture-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||!no_pg_environment())return NULL;
    const char *name=root+sizeof(prefix)-1U;
    if(strlen(name)!=sizeof("XXXXXX/models")-1U||strcmp(name+6U,"/models"))return NULL;
    for(size_t i=0;i<6U;++i)if(!((name[i]>='A'&&name[i]<='Z')||(name[i]>='a'&&name[i]<='z')||
        (name[i]>='0'&&name[i]<='9')))return NULL;
    char host[96],canonical[192];
    int hn=snprintf(host,sizeof(host),"%s%.6s/pg",prefix,name);
    int un=snprintf(canonical,sizeof(canonical),"postgresql:///vr_embedding_delete_fixture?host=%s&port=5432",host);
    if(hn<=0||(size_t)hn>=sizeof(host)||un<=0||(size_t)un>=sizeof(canonical)||!url||strcmp(url,canonical))return NULL;
    vr_snapshot_settings_owner *o=calloc(1,sizeof(*o));if(!o)return NULL;
    o->embedding_fixture=true;
    int sn=snprintf(o->fixture_socket,sizeof(o->fixture_socket),"%s/.s.PGSQL.5432",host);
    if(sn<=0||(size_t)sn>=sizeof(o->fixture_socket)||lstat(o->fixture_socket,&o->socket_stamp)||
       !S_ISSOCK(o->socket_stamp.st_mode)||!o->socket_stamp.st_uid)goto held;
    const char *keys[]={"host","port","dbname","connect_timeout","application_name","sslmode","gssencmode","passfile",NULL};
    const char *values[]={host,"5432","vr_embedding_delete_fixture","10","videoroll-c-embedding-delete-fixture","disable","disable","/dev/null",NULL};
    o->connection=PQconnectdbParams(keys,values,0);
    if(!o->connection||PQstatus(o->connection)!=CONNECTION_OK||PQtransactionStatus(o->connection)!=PQTRANS_IDLE||
       !fixture_peer(o,true)||PQsetnonblocking(o->connection,1))goto held;
    (void)PQsetNoticeProcessor(o->connection,drop_notice,NULL);return o;
held:
    vr_snapshot_settings_close(o);vr_error_set(e,VR_ERROR_UNAVAILABLE,"embedding fixture settings peer not qualified");return NULL;
}

/* Bounded positively selected subset: the real translate view trims an
 * explicitly nonblank string. All default/nonstring roots and overlarge
 * stored values held; never read unrelated raw provider credentials. */
static const char embedding_sql[]=
    "SELECT CASE WHEN pg_catalog.jsonb_typeof(value_json)='object' AND "
    "pg_catalog.jsonb_typeof(value_json->'rag_embedding_model_dir')='string' AND "
    "pg_catalog.octet_length(value_json::pg_catalog.text)<=4194304 AND "
    "pg_catalog.octet_length(value_json->>'rag_embedding_model_dir')<=4096 AND "
    "NOT pg_catalog.jsonb_path_exists(value_json,'lax $.**.\"$serde_json::private::RawValue\"') AND "
    "NOT pg_catalog.jsonb_path_exists(value_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') AND "
    "NOT pg_catalog.jsonb_path_exists(value_json,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') AND "
    "version IS NOT NULL AND updated_at IS NOT NULL AND pg_catalog.isfinite(updated_at) AND "
    "pg_catalog.current_setting('server_encoding')='UTF8' AND pg_catalog.current_setting('client_encoding')='UTF8' "
    "THEN value_json->>'rag_embedding_model_dir' END, "
    "CASE WHEN pg_catalog.octet_length(value_json::pg_catalog.text)<=4194304 "
    "THEN pg_catalog.encode(pg_catalog.sha256(pg_catalog.convert_to(pg_catalog.jsonb_build_array(version,updated_at AT TIME ZONE 'UTC',value_json)::pg_catalog.text,'UTF8')),'hex') END "
    "FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='subtitle.translate'";
static bool embedding_fixture_root(const char *path){
    static const char prefix[]="/tmp/vr-embedding-delete-fixture-";
    if(!path||strncmp(path,prefix,sizeof(prefix)-1U))return false;
    const char *name=path+sizeof(prefix)-1U;
    size_t n=strcspn(name,"/");
    if(n!=6U||strcmp(name+n,"/models"))return false;
    for(size_t i=0;i<n;++i)if(!((name[i]>='A'&&name[i]<='Z')||(name[i]>='a'&&name[i]<='z')||
        (name[i]>='0'&&name[i]<='9')))return false;
    return true;
}
bool vr_snapshot_settings_embedding_root(vr_snapshot_settings_owner *o,int64_t deadline,
    const atomic_bool *cancel,char **root,char digest[65],bool *uncertain){
    if(!root||*root||!digest||!uncertain)return false;
    *uncertain=false;digest[0]=0;
    if(!o||!o->connection||!live(deadline,cancel))return false;
    if(!fixture_peer(o,false)){discard(o);*uncertain=true;return false;}
    PGconn *c=o->connection;int fd=PQsocket(c),flags=fd<0?-1:fcntl(fd,F_GETFL);
    int64_t now=now_ms();if(now<0)return false;
    if(deadline>now+5000)deadline=now+5000;
    PGresult *r=NULL;char *selected=NULL;bool have=false;
    if(flags<0||!(flags&O_NONBLOCK)||PQstatus(c)!=CONNECTION_OK||PQtransactionStatus(c)!=PQTRANS_IDLE||
       PQisBusy(c)||(r=PQgetResult(c)))goto held;
    if(!command(o,"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY","BEGIN",deadline,cancel)||
       !command(o,"SET LOCAL statement_timeout='3000ms'","SET",deadline,cancel)||
       !command(o,"SET LOCAL search_path=pg_catalog,pg_temp","SET",deadline,cancel)||
       PQtransactionStatus(c)!=PQTRANS_INTRANS||
       !query(o,embedding_sql,PGRES_TUPLES_OK,NULL,deadline,cancel,&r)||
       PQtransactionStatus(c)!=PQTRANS_INTRANS||PQntuples(r)>1||PQnfields(r)!=2)goto held;
    if(PQntuples(r)==1&&!PQgetisnull(r,0,0)&&!PQgetisnull(r,0,1)){
        int n=PQgetlength(r,0,0);
        const char *value=PQgetvalue(r,0,0),*hash=PQgetvalue(r,0,1);
        size_t at=0,trim=0;
        if(n>0&&n<=4096&&value&&!memchr(value,0,(size_t)n)&&hash&&PQgetlength(r,0,1)==64&&
           vr_management_trim_unicode_space(value,(size_t)n,&at,&trim)&&trim){
            for(size_t i=0;i<64U;++i)if(!((hash[i]>='0'&&hash[i]<='9')||(hash[i]>='a'&&hash[i]<='f')))goto held;
            selected=strndup(value+at,trim);
            if(selected&&embedding_fixture_root(selected)){memcpy(digest,hash,64U);digest[64]=0;have=true;}
        }
    }
    PQclear(r);r=NULL;
    if(!command(o,"COMMIT","COMMIT",deadline,cancel)||PQtransactionStatus(c)!=PQTRANS_IDLE)goto held;
    if(!fixture_peer(o,false))goto held;
    if(have&&live(deadline,cancel)){*root=selected;return true;}
    free(selected);digest[0]=0;return false;
held:
    if(r)PQclear(r);free(selected);discard(o);*uncertain=true;digest[0]=0;return false;
}
#endif
