#define _GNU_SOURCE
#include "videoroll/assets_v2_draft.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include <sys/stat.h>
#include <sys/statfs.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#define FRAME_MAX (4U*1024U*1024U)
struct vr_assets_v2_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],task_id[37],asset_id[37],root[1024];
    dev_t root_dev,proc_dev;ino_t root_ino,proc_ino;uint64_t mount,proc_mount;
    /* Minting requires exclusive ownership of the fd table and trusted proc
     * namespace. Neither minting nor runtime activation is implemented. */
    bool exclusive_fd_table,trusted_proc_fd,request_consumed,download_request,range_present;
    char raw_id[64],range[8193];size_t range_length;
    bool db_close_uncertain;
    bool authenticated,private_db,private_namespaces,exclusive_root_db,tainted,download_active;
};
struct vr_assets_v2_download {
    vr_assets_v2_owner *owner;int root_fd,file_fd,slash_fd,named_fd,pin_fd,proc_fd,failed_close_fd;
    bool root_proven,file_proven,held;struct stat root_id,file_id;
    char key[1025],asset_id[37];vr_assets_v2_range_plan plan;
};
static vr_assets_v2_owner *registered=NULL;
static bool authority(const vr_assets_v2_owner *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_ASSETS_V2) && VR_ENABLE_QUALIFIED_ASSETS_V2 == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->authenticated&&a->private_db&&a->private_namespaces&&a->exclusive_root_db&&a->exclusive_fd_table&&a->trusted_proc_fd&&
       memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
       memchr(a->task_id,0,sizeof(a->task_id))&&memchr(a->asset_id,0,sizeof(a->asset_id))&&
       memchr(a->root,0,sizeof(a->root))&&a->root[0]=='/'&&a->root[1]&&
       !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool own_request(const vr_assets_v2_owner *a,bool download,const char *id,const char *range){
    if(!a||a->request_consumed||a->download_request!=download||!id||
       !memchr(a->raw_id,0,sizeof(a->raw_id))||strnlen(id,sizeof(a->raw_id))==sizeof(a->raw_id)||
       strcmp(id,a->raw_id)||a->range_present!=(range!=NULL))return false;
    if(!range)return a->range_length==0;
    return a->range_length<=8192U&&a->range[a->range_length]==0&&
       strnlen(range,8193U)==a->range_length&&memcmp(range,a->range,a->range_length)==0;
}
/* COMMIT is acknowledged by the common DB adapter (only the COMMIT tag
 * succeeds). It consumes the handle even on error, so poison owner and
 * retain the logical uncertainty rather than reuse it or publish. */
static bool finish_read(vr_db_transaction **tx,vr_assets_v2_owner *a,vr_error *e){
    if(!*tx)return true;
    vr_db_transaction *owned=*tx;*tx=NULL;
    vr_error saved={0};if(e)saved=*e;
    if(vr_db_transaction_commit(owned,e)){if(e)*e=saved;return true;}
    a->db_close_uncertain=true;a->tainted=true;return false;
}
static int fail(vr_error *e,int status,const char *why){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",why);return status;
}
static bool uuid(const char *s,char out[37]){
    if(!s||strnlen(s,64U)==64U)return false;
    unsigned char id[16];static const char hex[]="0123456789abcdef";
    if(!vr_agent_uuid_parse(s,strlen(s),id))return false;
    size_t at=0;for(size_t i=0;i<16U;++i){if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';out[at++]=hex[id[i]>>4U];out[at++]=hex[id[i]&15U];}
    out[at]=0;return true;
}
static bool empty_plan(const vr_assets_v2_range_plan *p){
    return p&&!p->status&&!p->size&&!p->start&&!p->end&&!p->length&&!p->mime&&!p->cache_control&&!p->accept_ranges&&!p->nosniff;
}
static bool ascii_space(unsigned char c){return c==' '||c=='\t'||c=='\r'||c=='\n'||c=='\f'||c=='\v';}
static bool u64_text(const char *s,size_t n,uint64_t *out){
    if(!n)return false;size_t at=s[0]=='+'?1U:0U;if(at==n)return false;uint64_t value=0;
    for(;at<n;at++){if(s[at]<'0'||s[at]>'9')return false;unsigned digit=(unsigned)(s[at]-'0');
        if(value>(UINT64_MAX-digit)/10U)return false;value=value*10U+digit;}
    *out=value;return true;
}
static bool ext_equal(const char *a,const char *b){
    for(;*a&&*b;a++,b++){unsigned char c=(unsigned char)*a;if(c>='A'&&c<='Z')c=(unsigned char)(c-'A'+'a');if(c!=(unsigned char)*b)return false;}
    return !*a&&!*b;
}
static const char *mime(const char *key){
    const char *dot=strrchr(key,'.'),*ext=dot?dot+1:key;
    if(ext_equal(ext,"mp4")||ext_equal(ext,"m4v"))return "video/mp4";
    if(ext_equal(ext,"webm"))return "video/webm";if(ext_equal(ext,"mkv"))return "video/x-matroska";
    if(ext_equal(ext,"mov"))return "video/quicktime";if(ext_equal(ext,"mp3"))return "audio/mpeg";
    if(ext_equal(ext,"wav"))return "audio/wav";if(ext_equal(ext,"m4a"))return "audio/mp4";
    if(ext_equal(ext,"flac"))return "audio/flac";if(ext_equal(ext,"srt"))return "application/x-subrip";
    if(ext_equal(ext,"ass"))return "text/plain; charset=utf-8";if(ext_equal(ext,"json"))return "application/json";
    if(ext_equal(ext,"png"))return "image/png";if(ext_equal(ext,"webp"))return "image/webp";
    if(ext_equal(ext,"jpg")||ext_equal(ext,"jpeg"))return "image/jpeg";return "application/octet-stream";
}
int vr_assets_v2_range_draft(const char *key,uint64_t size,const char *range,vr_assets_v2_range_plan *out,vr_error *e){
    if(!empty_plan(out)||!key||strnlen(key,1025U)>1024U||!vr_storage_key_valid(key,strlen(key)))return fail(e,400,"invalid storage key");
    if(!size)return fail(e,404,"asset file is empty");
    vr_assets_v2_range_plan p={.status=200,.size=size,.start=0,.end=size-1,.mime=mime(key),
        .cache_control="private, no-store",.accept_ranges="bytes",.nosniff="nosniff"};
    if(range){
        size_t n=strnlen(range,8193U);if(n>8192U)return fail(e,503,"asset Range outside qualified header bound");
        for(size_t i=0;i<n;++i)if((unsigned char)range[i]>=128U)return fail(e,503,"non-ASCII Range ingress not qualified");
        while(n&&ascii_space((unsigned char)*range)){range++;n--;}
        while(n&&ascii_space((unsigned char)range[n-1]))n--;
        if(n<6U||memcmp(range,"bytes=",6U)||memchr(range,',',n))goto invalid;
        range+=6;n-=6;const char *dash=memchr(range,'-',n);if(!dash)goto invalid;
        size_t l=(size_t)(dash-range),r=n-l-1;uint64_t value=0;
        if(!l){
            if(!u64_text(dash+1,r,&value)||!value)goto invalid;
            p.start=value>=size?0:size-value;
        }else{
            if(!u64_text(range,l,&p.start)||p.start>=size)goto invalid;
            if(r){if(!u64_text(dash+1,r,&value))goto invalid;p.end=value>=size?size-1:value;if(p.end<p.start)goto invalid;}
        }p.status=206;
    }
    p.length=p.end-p.start+1U;*out=p;return p.status;
invalid:return fail(e,400,"invalid or unsupported Range header");
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_assets_v2_owner *a,vr_error *e){
    const char *p[]={a->system_id,a->marker};
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b217.synthetic.assets' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,p,e);
}
static bool begin(vr_db_pool *db,const vr_assets_v2_owner *a,vr_db_transaction **tx,vr_error *e){
    return authority(a,db)&&vr_db_transaction_begin(db,tx,e)&&command(*tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL,e)&&
       command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,e)&&identity(*tx,a,e);
}
#define DATE_OK(field) "(isfinite(" field ") AND extract(year FROM " field " AT TIME ZONE 'UTC') BETWEEN 1 AND 9999)"
#define TS(field) "(to_char((" field ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||"  "CASE WHEN extract(microseconds FROM (" field "))::bigint%1000000=0 THEN ''"  " WHEN extract(microseconds FROM (" field "))::bigint%1000=0 THEN '.'||to_char((" field ") AT TIME ZONE 'UTC','MS')"  " ELSE '.'||to_char((" field ") AT TIME ZONE 'UTC','US') END||'Z')"
#define ASSET_VALID "id IS NOT NULL AND task_id IS NOT NULL AND kind::text IS NOT NULL AND storage_key IS NOT NULL AND created_at IS NOT NULL AND " DATE_OK("created_at")  " AND pg_typeof(id)='uuid'::regtype AND pg_typeof(task_id)='uuid'::regtype AND pg_typeof(storage_key)='text'::regtype"  " AND pg_typeof(sha256) IN ('text'::regtype,'character varying'::regtype) AND pg_typeof(size_bytes)='bigint'::regtype AND pg_typeof(duration_ms)='bigint'::regtype"  " AND pg_typeof(created_at)='timestamp with time zone'::regtype"
static const char list_sql[]=
    "WITH projected AS MATERIALIZED (SELECT created_at,CASE WHEN " ASSET_VALID " THEN jsonb_build_object('id',id,'task_id',task_id,'kind',kind::text,"
    "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,'duration_ms',duration_ms,'created_at'," TS("created_at") ") END AS value"
    " FROM assets WHERE task_id=$1::uuid)"
    " SELECT CASE WHEN count(*)<=20000 AND COALESCE(bool_and(value IS NOT NULL AND octet_length(value::text)<=16384),true)"
    " AND COALESCE(sum(octet_length(value::text)),0)+count(*)*2<=4194304 THEN COALESCE(jsonb_agg(value ORDER BY created_at DESC),'[]'::jsonb)::text END FROM projected";
/* Exact native detail projection shared with raw upload postcommit. */
const char *vr_asset_info_detail_projection_sql(void);
const char *vr_asset_info_detail_projection_sql(void){
    return "SELECT CASE WHEN " ASSET_VALID " THEN jsonb_build_object('id',id,'task_id',task_id,'kind',kind::text,"
        "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,'duration_ms',duration_ms,'created_at'," TS("created_at") ")::text END"
        " FROM public.assets WHERE id=$1::uuid";
}
static bool copy_row(vr_db_result *r,char **out,size_t cap){
    size_t n=0;const char *v=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,&n):NULL;
    if(!out||*out||!v||n>cap||memchr(v,0,n))return false;
    char *text=malloc(n+1);if(!text)return false;memcpy(text,v,n);text[n]=0;*out=text;return true;
}
int vr_assets_v2_list_draft(vr_db_pool *db,const vr_assets_v2_owner *a,const char *task,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response||!alive(cancel)||!authority(a,db)||a->download_active)return fail(e,503,"asset list owner not qualified");
    char id[37];if(!uuid(task,id))return fail(e,400,"invalid task identifier");if(strcmp(id,a->task_id)||!own_request(a,false,task,NULL))return fail(e,503,"asset list task/request not owned");
    registered->request_consumed=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;int code=503;const char *p=id;
    if(!begin(db,a,&tx,e)||!vr_db_transaction_query(tx,"SELECT COALESCE(id IS NOT NULL AND source_type::text IS NOT NULL AND status::text IS NOT NULL"
       " AND pg_typeof(id)='uuid'::regtype AND pg_typeof(source_url) IN ('text'::regtype,'character varying'::regtype)"
       " AND pg_typeof(error_code) IN ('text'::regtype,'character varying'::regtype)"
       " AND pg_typeof(error_message) IN ('text'::regtype,'character varying'::regtype)"
       " AND priority IS NOT NULL AND pg_typeof(priority)='integer'::regtype AND created_at IS NOT NULL AND updated_at IS NOT NULL"
       " AND pg_typeof(created_at)='timestamp with time zone'::regtype AND pg_typeof(updated_at)='timestamp with time zone'::regtype AND "
       DATE_OK("created_at") " AND " DATE_OK("updated_at") ",false) FROM tasks WHERE id=$1::uuid",1,&p,&r,e))goto done;
    if(!vr_db_result_rows(r)){char msg[48];snprintf(msg,sizeof(msg),"task %s",id);code=fail(e,404,msg);goto done;}
    const char *valid=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;if(!valid||strcmp(valid,"t"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancel)||!vr_db_transaction_query(tx,list_sql,1,&p,&r,e)||!copy_row(r,&prepared,FRAME_MAX)||!identity(tx,a,e))goto done;
    code=200;
done:vr_db_result_free(r);
    if(!finish_read(&tx,registered,e)||!authority(a,db)||!alive(cancel)){free(prepared);return fail(e,503,"asset list owner or transaction close uncertain");}
    if(code==200)*response=prepared;
    else{free(prepared);if(code==404){char msg[48];snprintf(msg,sizeof(msg),"task %s",id);return fail(e,404,msg);}}
    return code;
}
static bool consumed(vr_assets_v2_download *h,int *p){
    if(*p<0)return true;
    int fd=*p;*p=-1;if(!close(fd))return true;
    h->failed_close_fd=fd;h->held=true;h->owner->tainted=true;return false;
}
static bool root_open(vr_assets_v2_download *h,int *out){
    if(*out>=0||h->slash_fd>=0||h->held)return false;
    h->slash_fd=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC);if(h->slash_fd<0)return false;
    struct open_how how={.flags=O_PATH|O_DIRECTORY|O_CLOEXEC,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    *out=(int)syscall(SYS_openat2,h->slash_fd,h->owner->root+1,&how,sizeof(how));
    return consumed(h,&h->slash_fd)&&*out>=0;
}
static int file_open(int root,const char *key,int flags){
    struct open_how how={.flags=(uint64_t)(flags|O_CLOEXEC|O_NOFOLLOW),.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_XDEV};
    return (int)syscall(SYS_openat2,root,key,&how,sizeof(how));
}
static bool mount(int fd,uint64_t expected){
    struct statx s={0};return !statx(fd,"",AT_EMPTY_PATH|AT_STATX_SYNC_AS_STAT,STATX_MNT_ID,&s)&&(s.stx_mask&STATX_MNT_ID)&&s.stx_mnt_id==expected;
}
static bool same(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool root_exact(vr_assets_v2_download *h){
    struct stat a,b;if(!root_open(h,&h->named_fd))return false;
    bool ok=!fstat(h->named_fd,&a)&&!fstat(h->root_fd,&b)&&same(&a,&b)&&same(&b,&h->root_id)&&
       b.st_dev==h->owner->root_dev&&b.st_ino==h->owner->root_ino&&mount(h->named_fd,h->owner->mount)&&mount(h->root_fd,h->owner->mount);
    return consumed(h,&h->named_fd)&&ok;
}
static bool file_exact(vr_assets_v2_download *h){
    if(h->held||h->named_fd>=0)return false;
    struct stat a,b;h->named_fd=file_open(h->root_fd,h->key,O_PATH);
    bool ok=h->named_fd>=0&&!fstat(h->named_fd,&a)&&!fstat(h->file_fd,&b)&&same(&a,&b)&&same(&b,&h->file_id)&&
       S_ISREG(b.st_mode)&&b.st_size==h->file_id.st_size&&a.st_size==b.st_size&&
       b.st_mtim.tv_sec==h->file_id.st_mtim.tv_sec&&b.st_mtim.tv_nsec==h->file_id.st_mtim.tv_nsec&&
       b.st_ctim.tv_sec==h->file_id.st_ctim.tv_sec&&b.st_ctim.tv_nsec==h->file_id.st_ctim.tv_nsec&&
       mount(h->named_fd,h->owner->mount)&&mount(h->file_fd,h->owner->mount);
    return consumed(h,&h->named_fd)&&ok;
}
static bool retain(vr_assets_v2_download *h,vr_error *e){h->held=true;h->owner->tainted=true;fail(e,503,"asset descriptor ownership/release uncertain; retained");return false;}
/* Open a path-only regular inode first, then open its own proc fd link.
 * No reading or opening the path itself as a data/device endpoint. The
 * private owner must prove exclusive fd table and proc directory identity. */
static int reopen_pin(vr_assets_v2_download *h,vr_error *e){
    struct stat probe,opened;struct statfs fs;
    if(!authority(h->owner,h->owner->db)||h->pin_fd<0||
       fstat(h->pin_fd,&probe)||!same(&probe,&h->file_id)||!S_ISREG(probe.st_mode)||
       !mount(h->pin_fd,h->owner->mount))return fail(e,503,"asset pin not qualified");
    h->proc_fd=open("/proc/self/fd",O_PATH|O_DIRECTORY|O_CLOEXEC);
    if(h->proc_fd<0||fstat(h->proc_fd,&opened)||fstatfs(h->proc_fd,&fs)||
       fs.f_type!=PROC_SUPER_MAGIC||opened.st_dev!=h->owner->proc_dev||
       opened.st_ino!=h->owner->proc_ino||!mount(h->proc_fd,h->owner->proc_mount))
       return fail(e,503,"asset proc descriptor namespace not qualified");
    char fd[32];int n=snprintf(fd,sizeof(fd),"%d",h->pin_fd);
    if(n<=0||(size_t)n>=sizeof(fd))return fail(e,503,"asset pin identifier unavailable");
    h->file_fd=openat(h->proc_fd,fd,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(h->file_fd<0||fstat(h->file_fd,&opened)||!S_ISREG(opened.st_mode)||
       !same(&opened,&h->file_id)||!mount(h->file_fd,h->owner->mount)||
       opened.st_size!=h->file_id.st_size)return fail(e,503,"asset reopened descriptor not qualified");
    h->file_proven=true;
    if(!consumed(h,&h->proc_fd)||!consumed(h,&h->pin_fd))return fail(e,503,"asset temporary descriptor release uncertain");
    return 200;
}
bool vr_assets_v2_download_close_draft(vr_assets_v2_download **pp,vr_error *e){
    if(!pp||!*pp)return false;vr_assets_v2_download *h=*pp;
    if(h->held)return false;
    if(h->slash_fd>=0||h->named_fd>=0||h->pin_fd>=0||h->proc_fd>=0)return retain(h,e);
    if(!authority(h->owner,h->owner->db)||(h->root_fd>=0&&(!h->root_proven||!root_exact(h)))||
       (h->file_fd>=0&&(!h->file_proven||!file_exact(h))))return retain(h,e);
    if(h->file_fd>=0&&(!authority(h->owner,h->owner->db)||!root_exact(h)||!file_exact(h)||!consumed(h,&h->file_fd)))return retain(h,e);
    if(h->root_fd>=0&&(!authority(h->owner,h->owner->db)||!root_exact(h)||!consumed(h,&h->root_fd)))return retain(h,e);
    h->owner->download_active=false;*pp=NULL;free(h);return true;
}
int vr_assets_v2_download_prepare_draft(vr_db_pool *db,const vr_assets_v2_owner *a,const char *id,const char *range,
    const atomic_bool *cancel,vr_assets_v2_download **out,vr_assets_v2_range_plan *plan,vr_error *e){
    if(!out||*out||!empty_plan(plan)||!alive(cancel)||!authority(a,db)||a->download_active)return fail(e,503,"asset download owner not qualified");
    char asset[37];if(!uuid(id,asset))return fail(e,400,"invalid asset identifier");if(strcmp(asset,a->asset_id)||!own_request(a,true,id,range))return fail(e,503,"asset download/request not owned");
    registered->request_consumed=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *key=NULL;vr_assets_v2_download *h=NULL;int code=503;const char *p=asset;
    if(!begin(db,a,&tx,e)||!vr_db_transaction_query(tx,"SELECT CASE WHEN " ASSET_VALID " THEN CASE WHEN octet_length(storage_key)<=1024 THEN storage_key ELSE '' END END FROM assets WHERE id=$1::uuid",1,&p,&r,e))goto done;
    if(!vr_db_result_rows(r)){code=fail(e,404,"asset not found");goto done;}
    if(!copy_row(r,&key,1024U))goto done;
    if(!vr_storage_key_valid(key,strlen(key))){code=fail(e,400,"invalid storage key");goto done;}
    if(!alive(cancel)||!authority(a,db)||!identity(tx,a,e))goto done;
    h=calloc(1,sizeof(*h));if(!h){code=500;goto done;}h->owner=registered;h->owner->download_active=true;
    h->root_fd=h->file_fd=h->slash_fd=h->named_fd=h->pin_fd=h->proc_fd=h->failed_close_fd=-1;strcpy(h->asset_id,asset);strcpy(h->key,key);
    if(!root_open(h,&h->root_fd)||fstat(h->root_fd,&h->root_id)||!S_ISDIR(h->root_id.st_mode)||!root_exact(h))goto done;
    h->root_proven=true;
    h->pin_fd=file_open(h->root_fd,h->key,O_PATH);
    if(h->pin_fd<0){code=errno==ELOOP?fail(e,400,"symbolic link in storage path"):fail(e,500,"asset file unavailable");goto done;}
    if(fstat(h->pin_fd,&h->file_id))goto done;
    if(S_ISLNK(h->file_id.st_mode)){code=fail(e,400,"symbolic link in storage path");if(!consumed(h,&h->pin_fd))code=503;goto done;}
    if(!S_ISREG(h->file_id.st_mode)||h->file_id.st_size<0||!mount(h->pin_fd,h->owner->mount))goto done;
    if(reopen_pin(h,e)!=200||!file_exact(h))goto done;
    code=vr_assets_v2_range_draft(h->key,(uint64_t)h->file_id.st_size,a->range_present?a->range:NULL,&h->plan,e);
    if(code!=200&&code!=206)goto done;
    if(!alive(cancel)||!authority(a,db)||!root_exact(h)||!file_exact(h)||!identity(tx,a,e)){code=503;goto done;}
    if(!finish_read(&tx,registered,e)){code=503;goto done;}
    if(!authority(a,db)||!alive(cancel)||!root_exact(h)||!file_exact(h)){code=503;goto done;}
done:vr_db_result_free(r);free(key);
    if(!finish_read(&tx,registered,e)||!authority(a,db)||!alive(cancel))code=503;
    if((code==200||code==206)&&h){
        /* Ownership and plan become visible together only after the final
         * acknowledgement, descriptor rechecks and cancellation check. */
        *out=h;*plan=h->plan;return code;
    }
    if(h&&!vr_assets_v2_download_close_draft(&h,e)){*out=h;code=503;}
    if(code==503)return fail(e,503,"asset download owner/descriptor/transaction not qualified");
    return code;
}
/* No raw fd extraction, read, seek, write or HTTP response here. Future
 * stream owner must consume this exact private descriptor and range with
 * bounded lifetime/rechecks; no arbitrary path or root supplied by caller. */
