/* Deliberately included only for explicitly requested Debug draft source,
 * reusing V1's descriptor path and filename helpers without changing V1. */
#include "videoroll/playout_v2_import_draft.h"
#include "videoroll/crypto.h"
#include <linux/openat2.h>
#include <linux/magic.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#define PI_TITLE_CAP 65536U
#define PI_ROW_CAP 16384U
struct vr_playout_import_owner {
    vr_db_pool *db;
    char task_id[37],asset_id[37];
    bool has_asset,has_part,has_title;
    uint8_t part;
    int32_t channel;
    char title[PI_TITLE_CAP+1U];size_t title_length;
    /* Future issuer attests exclusive isolated fixture roots and namespace,
     * no mutable pathname peers; identity is checked again on held FDs. */
    char storage_root[PATH_MAX],playout_root[PATH_MAX];
    dev_t storage_dev,playout_dev,proc_dev;ino_t storage_ino,playout_ino,proc_ino;
    uint64_t storage_mount,playout_mount,proc_mount;
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,cancel_bound,tainted,attempt_bound,attempted,acknowledged;
    const atomic_bool *cancel_identity;
    /* Failed close may already have consumed the fd. Retain its number and
     * errno as evidence only, never as a descriptor to close/reuse. */
    struct {int fd,error;} uncertain_close[8];
    size_t uncertain_close_count;
    bool uncertain_close_overflow;
    /* Transfer handoff remains held, with exact immutable evidence only.
     * No numeric FD is retained/reused after close. */
    char selected_asset[37],source_key[VR_PLAYOUT_RELATIVE_LIMIT+1U],source_sha[65];
    uint64_t source_size;
    struct stat source_identity,parent_identity,leaf_identity;
    bool destination_existed,historical;
    char relative[VR_PLAYOUT_RELATIVE_LIMIT+1U],absolute[PATH_MAX+VR_PLAYOUT_RELATIVE_LIMIT+2U];
    char historical_id[37],historical_row[PI_ROW_CAP+1U];
    char proposed_id[37],previous_id[37],expected_id[37],ack_id[37];
};
static bool pi_authority(const vr_playout_import_owner *o){(void)o;return false;}
static bool pi_current(vr_playout_import_owner *o,vr_db_pool *db,const atomic_bool *c){
    return pi_authority(o)&&o&&o->db==db&&c&&!atomic_load(c)&&!atomic_load(&o->tainted)&&
        (!atomic_load(&o->consumed)||(atomic_load(&o->cancel_bound)&&o->cancel_identity==c));
}
static bool pi_atom(const char *s,size_t n,const char *alphabet){
    for(size_t i=0;i<n;i++)if(!s[i]||!strchr(alphabet,s[i]))return false;
    return true;
}
static bool pi_name(const char s[64]){
    const char *end=memchr(s,0,64);
    return end&&end-s>8&&!memcmp(s,"vr_b246_",8)&&
        pi_atom(s,(size_t)(end-s),"abcdefghijklmnopqrstuvwxyz0123456789_");
}
static bool pi_system(const char s[21]){
    const char *end=memchr(s,0,21);
    return end&&end!=s&&pi_atom(s,(size_t)(end-s),"0123456789");
}
static bool pi_uuid(const char s[37]){
    if(s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool pi_new_uuid(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    const char *hex="0123456789abcdef";size_t pos=0;
    for(size_t i=0;i<sizeof(b);i++){
        if(i==4U||i==6U||i==8U||i==10U)out[pos++]='-';
        out[pos++]=hex[b[i]>>4];out[pos++]=hex[b[i]&15U];
    }
    out[pos]=0;vr_crypto_clear(b,sizeof(b));return true;
}
static bool pi_path(const char p[PATH_MAX]){
    const char *end=memchr(p,0,PATH_MAX);
    return end&&end-p>13&&!memcmp(p,"/tmp/vr_b246_",13)&&vr_storage_key_valid(p+1,(size_t)(end-p)-1U);
}
static bool pi_command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool pi_rows(const vr_db_result *r,size_t cols,size_t max){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_columns(r)==cols&&vr_db_result_rows(r)<=max;
}
static bool pi_copy(vr_db_result *r,size_t col,char *dst,size_t cap){
    size_t n=0;const char *p=vr_db_result_value(r,0,col,&n);
    if(!p||n>=cap||memchr(p,0,n))return false;
    memcpy(dst,p,n);dst[n]=0;return true;
}
static bool pi_fence(vr_db_transaction *tx,vr_playout_import_owner *o,vr_db_pool *db,
    const atomic_bool *c,vr_error *e){
    if(!pi_current(o,db,c)||!pi_command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_playout_import.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&
        pi_rows(r,1,1)&&vr_db_result_rows(r)==1;
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok;
}
static bool pi_begin(vr_db_pool *db,vr_playout_import_owner *o,const atomic_bool *c,
    vr_db_transaction **tx,bool readonly,vr_error *e){
    return pi_current(o,db,c)&&vr_db_transaction_begin(db,tx,e)&&
        (!readonly||pi_command(*tx,"SET TRANSACTION READ ONLY",e))&&
        pi_command(*tx,"SET LOCAL statement_timeout='3s'",e)&&pi_command(*tx,"SET LOCAL lock_timeout='250ms'",e)&&
        pi_fence(*tx,o,db,c,e);
}
static bool pi_reject(vr_playout_import_result *out,unsigned status,vr_error *e,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:VR_ERROR_CONFLICT,"%s",detail);
    out->state=VR_PLAYOUT_IMPORT_REJECTED;out->status=status;return true;
}
static bool pi_same_stat(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool pi_mount(int fd,uint64_t expected){
    struct statx st={0};
    return !statx(fd,"",AT_EMPTY_PATH|AT_STATX_SYNC_AS_STAT,STATX_MNT_ID,&st)&&
        (st.stx_mask&STATX_MNT_ID)&&st.stx_mnt_id==expected;
}
static bool pi_close(vr_playout_import_owner *o,int *fd){
    if(*fd<0)return true;
    int owned=*fd;*fd=-1;
    if(close(owned)==0)return true;
    int cause=errno;
    if(o->uncertain_close_count<sizeof(o->uncertain_close)/sizeof(o->uncertain_close[0])){
        size_t i=o->uncertain_close_count++;
        o->uncertain_close[i].fd=owned;o->uncertain_close[i].error=cause;
    }else o->uncertain_close_overflow=true;
    atomic_store(&o->tainted,true);return false;
}
/* Native path-only descriptor operations never use V1 helpers that hide
 * intermediate close outcomes. No openat fallback on unsupported kernels. */
static int pi_openat2(int dir,const char *path,uint64_t flags,uint64_t resolve){
#ifdef SYS_openat2
    struct open_how how={.flags=flags,.resolve=resolve};
    return (int)syscall(SYS_openat2,dir,path,&how,sizeof(how));
#else
    (void)dir;(void)path;(void)flags;(void)resolve;errno=ENOSYS;return -1;
#endif
}
static int pi_open_root(vr_playout_import_owner *o,const char *path,dev_t dev,ino_t ino,uint64_t mount,vr_error *e){
    int slash=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC),fd=-1;struct stat st;
    bool ok=false;
    if(slash<0)goto done;
    fd=pi_openat2(slash,path+1,O_PATH|O_DIRECTORY|O_CLOEXEC,
        RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS);
    if(fd<0||fstat(fd,&st)||!S_ISDIR(st.st_mode)||st.st_dev!=dev||st.st_ino!=ino||!pi_mount(fd,mount))goto done;
    ok=true;
done:
    if(!pi_close(o,&slash))ok=false;
    if(ok)return fd;
    (void)pi_close(o,&fd);vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout root descriptor unqualified");
    return -1;
}
static bool pi_root_match(vr_playout_import_owner *o,int fd,const char *path,dev_t dev,ino_t ino,uint64_t mount){
    struct stat a,b;vr_error local={0};
    int reopened=pi_open_root(o,path,dev,ino,mount,&local);
    if(reopened<0)return false;
    bool ok=!fstat(fd,&a)&&!fstat(reopened,&b)&&S_ISDIR(a.st_mode)&&S_ISDIR(b.st_mode)&&
        a.st_dev==dev&&a.st_ino==ino&&b.st_dev==dev&&b.st_ino==ino&&pi_mount(fd,mount);
    bool closed=pi_close(o,&reopened);return ok&&closed;
}
typedef struct {
    vr_playout_import_owner *o;vr_db_pool *db;const atomic_bool *cancel;
    int storage_fd,root_fd;
} pi_files;
static bool pi_files_current(pi_files *f){
    vr_playout_import_owner *o=f->o;
    return pi_current(o,f->db,f->cancel)&&
        pi_root_match(o,f->storage_fd,o->storage_root,o->storage_dev,o->storage_ino,o->storage_mount)&&
        pi_root_match(o,f->root_fd,o->playout_root,o->playout_dev,o->playout_ino,o->playout_mount);
}
static bool pi_digest_guard(void *context,vr_error *e){
    if(pi_files_current(context))return true;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout source owner changed");return false;
}
/* Open only an O_PATH pin first. Prove regular, exact mount/inode before
 * opening the corresponding trusted proc fd link for data; never reopen
 * by the mutable source pathname as a data endpoint. */
static int pi_open_source(pi_files *f,uint64_t *size,vr_error *e){
    vr_playout_import_owner *o=f->o;
    int pin=-1,proc=-1,data=-1;struct stat a,b,p;struct statfs fs;bool ok=false;
    if(!pi_files_current(f))goto done;
    pin=pi_openat2(f->storage_fd,o->source_key,O_PATH|O_CLOEXEC|O_NOFOLLOW,
        RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_XDEV);
    if(pin<0||fstat(pin,&a)||!S_ISREG(a.st_mode)||a.st_size<0||!pi_mount(pin,o->storage_mount))goto done;
    proc=open("/proc/self/fd",O_PATH|O_DIRECTORY|O_CLOEXEC);
    if(proc<0||fstat(proc,&p)||fstatfs(proc,&fs)||fs.f_type!=PROC_SUPER_MAGIC||!S_ISDIR(p.st_mode)||
        p.st_dev!=o->proc_dev||p.st_ino!=o->proc_ino||!pi_mount(proc,o->proc_mount))goto done;
    char name[32];int n=snprintf(name,sizeof(name),"%d",pin);
    if(n<=0||(size_t)n>=sizeof(name)||!pi_files_current(f))goto done;
    data=openat(proc,name,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(data<0||fstat(data,&b)||!S_ISREG(b.st_mode)||!pi_same_stat(&a,&b)||!pi_mount(data,o->storage_mount))goto done;
    *size=(uint64_t)b.st_size;ok=true;
done:
    if(!pi_close(o,&proc))ok=false;
    if(!pi_close(o,&pin))ok=false;
    if(ok&&pi_files_current(f))return data;
    (void)pi_close(o,&data);vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout source descriptor unqualified");
    return -1;
}
static bool pi_open_dest(vr_playout_import_owner *o,int root,const char *relative,
    playout_destination *d,bool *exists,vr_error *e){
    if(!relative_valid(relative,e)||strlen(relative)>VR_PLAYOUT_RELATIVE_LIMIT||
       d->directory>=0||!exists)return false;
    const char *slash=strrchr(relative,'/');if(!slash||slash==relative||!slash[1])return false;
    size_t parent_len=(size_t)(slash-relative),leaf_len=strlen(slash+1);
    if(leaf_len>NAME_MAX)return false;
    char parent[VR_PLAYOUT_RELATIVE_LIMIT+1U];memcpy(parent,relative,parent_len);parent[parent_len]=0;
    int directory=pi_openat2(root,parent,O_PATH|O_DIRECTORY|O_CLOEXEC,
        RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_XDEV);
    int leaf=-1;struct stat st;bool ok=false;
    if(directory<0||fstat(directory,&st)||!S_ISDIR(st.st_mode)||!pi_mount(directory,o->playout_mount))goto done;
    leaf=pi_openat2(directory,slash+1,O_PATH|O_CLOEXEC|O_NOFOLLOW,
        RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_XDEV);
    if(leaf<0){
        if(errno!=ENOENT)goto done;
        *exists=false;
    }else{
        if(fstat(leaf,&st)||!S_ISREG(st.st_mode)||!pi_mount(leaf,o->playout_mount))goto done;
        *exists=true;
    }
    ok=true;
done:
    if(!pi_close(o,&leaf))ok=false;
    if(ok){d->directory=directory;memcpy(d->basename,slash+1,leaf_len+1U);return true;}
    (void)pi_close(o,&directory);
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout destination descriptor unqualified");return false;
}
static bool pi_source_current(pi_files *f,int source, const struct stat *pinned,vr_error *e){
    struct stat a,b;uint64_t size=0;
    if(!pi_files_current(f)||fstat(source,&a)||!pi_same_stat(&a,pinned))return false;
    int reopened=pi_open_source(f,&size,e);
    if(reopened<0)return false;
    bool ok=!fstat(reopened,&b)&&pi_same_stat(&b,pinned)&&size==f->o->source_size;
    bool closed=pi_close(f->o,&reopened);
    return ok&&closed&&pi_files_current(f);
}
static bool pi_dest_current(const playout_destination *d,bool exists,const struct stat *parent,const struct stat *leaf){
    struct stat p,l;
    /* Parent may acquire unrelated mtime changes; inode/device/type pin only.
     * Sole-owner qualification is a separate mandatory authority. */
    if(fstat(d->directory,&p)||!S_ISDIR(p.st_mode)||p.st_dev!=parent->st_dev||p.st_ino!=parent->st_ino)return false;
    if(!fstatat(d->directory,d->basename,&l,AT_SYMLINK_NOFOLLOW))
        return exists&&S_ISREG(l.st_mode)&&pi_same_stat(&l,leaf);
    return !exists&&errno==ENOENT;
}
static bool pi_capture_dest(vr_playout_import_owner *o,playout_destination *d,bool exists){
    if(fstat(d->directory,&o->parent_identity)||!S_ISDIR(o->parent_identity.st_mode))return false;
    o->destination_existed=exists;
    if(exists&&(fstatat(d->directory,d->basename,&o->leaf_identity,AT_SYMLINK_NOFOLLOW)||
       !S_ISREG(o->leaf_identity.st_mode)))return false;
    return pi_dest_current(d,exists,&o->parent_identity,&o->leaf_identity);
}
static bool pi_reopen_dest(pi_files *f,const playout_destination *original,vr_error *e){
    playout_destination again={-1,{0}};bool exists=false;
    vr_playout_import_owner *o=f->o;
    if(!pi_files_current(f)||!pi_dest_current(original,o->destination_existed,&o->parent_identity,&o->leaf_identity))
        return false;
    bool ok=pi_open_dest(o,f->root_fd,o->relative,&again,&exists,e)&&
        exists==o->destination_existed&&!strcmp(again.basename,original->basename)&&
        pi_dest_current(&again,exists,&o->parent_identity,&o->leaf_identity);
    bool closed=pi_close(o,&again.directory);
    if(!closed)atomic_store(&o->tainted,true);
    return ok&&closed&&pi_files_current(f);
}
/* Exact Rust char::is_whitespace and char::is_control sets. Map controls
 * and forbidden filename chars BEFORE whitespace normalization, and
 * trim/reserved-check the full sanitized name BEFORE byte truncation. */
static bool pi_ws(UChar32 c){
    return (c>=9&&c<=13)||c==0x20||c==0x85||c==0xA0||c==0x1680||
        (c>=0x2000&&c<=0x200A)||c==0x2028||c==0x2029||c==0x202F||c==0x205F||c==0x3000;
}
static bool pi_blank(const char *s,size_t n,bool *blank){
    int32_t i=0;*blank=true;const uint8_t *bytes=(const uint8_t *)s;
    while((size_t)i<n){
        UChar32 cp;U8_NEXT(bytes,i,(int32_t)n,cp);
        if(cp<0)return false;
        if(!pi_ws(cp))*blank=false;
    }
    return true;
}
static bool pi_reserved(const char *s,size_t n){
    size_t first=0;while(first<n&&s[first]!='.')first++;
    if(first!=3U&&first!=4U)return false;
    char up[5]={0};
    for(size_t i=0;i<first;i++){unsigned char b=(unsigned char)s[i];up[i]=(char)(b>='a'&&b<='z'?b-'a'+'A':b);}
    return !strcmp(up,"CON")||!strcmp(up,"PRN")||!strcmp(up,"AUX")||!strcmp(up,"NUL")||
        (first==4U&&(!memcmp(up,"COM",3)||!memcmp(up,"LPT",3))&&up[3]>='1'&&up[3]<='9');
}
static bool pi_filename(const char *title,size_t title_len,const char *key,const char *asset,
    char output[VR_PLAYOUT_FILENAME_LIMIT+1U],char ext[5],vr_error *e){
    bool blank=false;
    if(!ascii_extension(key,ext,e)||title_len>PI_TITLE_CAP||!pi_blank(title,title_len,&blank))return false;
    const char *chosen=title;size_t n=title_len;
    if(blank){
        chosen=strrchr(key,'/');chosen=chosen?chosen+1:key;
        const char *dot=strrchr(chosen,'.');
        n=dot&&dot!=chosen?(size_t)(dot-chosen):strlen(chosen);
    }
    if(n>PI_TITLE_CAP)return false;
    char *full=malloc(n+1U);
    if(!full){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native playout filename allocation failed");return false;}
    const uint8_t *bytes=(const uint8_t *)chosen;
    int32_t i=0;size_t used=0;bool pending=false,ok=false;
    while((size_t)i<n){
        int32_t start=i;UChar32 cp;U8_NEXT(bytes,i,(int32_t)n,cp);
        if(cp<0)goto done;
        bool mapped=(cp>=0&&cp<=31)||(cp>=0x7f&&cp<=0x9f)||cp=='/'||cp=='\\'||cp==':'||
            cp=='*'||cp=='?'||cp=='"'||cp=='<'||cp=='>'||cp=='|';
        if(!mapped&&pi_ws(cp)){if(used)pending=true;continue;}
        if(pending){full[used++]=' ';pending=false;}
        if(mapped)full[used++]='_';
        else{size_t bytes_n=(size_t)(i-start);memcpy(full+used,chosen+(size_t)start,bytes_n);used+=bytes_n;}
    }
    full[used]=0;
    size_t lead=0,end=used;
    while(lead<end&&(full[lead]==' '||full[lead]=='.'))lead++;
    while(end>lead&&(full[end-1]==' '||full[end-1]=='.'))end--;
    const char *name=full+lead;size_t length=end-lead;char fallback[32];
    if(!length||pi_reserved(name,length)){
        int z=snprintf(fallback,sizeof(fallback),"视频-%.8s",asset);
        if(z<=0||(size_t)z>=sizeof(fallback))goto done;
        name=fallback;length=(size_t)z;
    }
    size_t max=VR_PLAYOUT_FILENAME_LIMIT-strlen(ext)-1U;
    char trimmed[VR_PLAYOUT_FILENAME_LIMIT+1U];
    size_t cut=length<max?length:max;
    /* Boundary check only if cutting before the end. */
    while(cut<length&&cut&&((unsigned char)name[cut]&0xC0U)==0x80U)cut--;
    while(cut&&(name[cut-1]==' '||name[cut-1]=='.'))cut--;
    memcpy(trimmed,name,cut);trimmed[cut]=0;
    int z=snprintf(output,VR_PLAYOUT_FILENAME_LIMIT+1U,"%s.%s",trimmed,ext);
    ok=z>0&&(size_t)z<=VR_PLAYOUT_FILENAME_LIMIT;
done:
    free(full);return ok;
}
#define PI_UTC_US(f) "to_char(" f " AT TIME ZONE 'UTC','US')"
#define PI_UTC(f) "(to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN " PI_UTC_US(f) "='000000' THEN '' WHEN right(" PI_UTC_US(f) ",3)='000' THEN '.'||left(" PI_UTC_US(f) ",3) ELSE '.'||" PI_UTC_US(f) " END||'Z')"
#define PI_DATE_OK(f) "(isfinite(" f ") AND extract(year FROM " f " AT TIME ZONE 'UTC') BETWEEN 1 AND 9999)"
/* Rust Database::task full TaskInfo qualification without exporting private
 * free-form text; no V1 runtime_owner visibility predicate. */
static const char pi_task_sql[]=
    "SELECT CASE WHEN id IS NOT NULL AND source_type IS NOT NULL AND status IS NOT NULL"
    " AND priority IS NOT NULL AND created_at IS NOT NULL AND updated_at IS NOT NULL"
    " AND " PI_DATE_OK("created_at") " AND " PI_DATE_OK("updated_at")
    " AND current_setting('server_encoding')='UTF8'"
    " AND COALESCE(octet_length(source_url),0)+COALESCE(octet_length(error_message),0)"
    " +COALESCE(octet_length(error_code),0)<=1048576 THEN 't' ELSE 'f' END"
    " FROM tasks WHERE id=$1::uuid";
/* Rust AssetInfo fields: optional digest/size/duration are typed SQL schema
 * fields, never substitute or guess those values for file checks. */
static const char pi_asset_sql[]=
    "SELECT id::text,task_id::text,kind::text,storage_key,"
    " CASE WHEN id IS NOT NULL AND task_id IS NOT NULL AND kind IS NOT NULL AND storage_key IS NOT NULL"
    " AND created_at IS NOT NULL AND " PI_DATE_OK("created_at") " AND current_setting('server_encoding')='UTF8'"
    " AND COALESCE(octet_length(sha256),0)<=1024 THEN 't' ELSE 'f' END"
    " FROM assets WHERE id=$1::uuid";
static const char pi_p2_sql[]=
    "SELECT job_id::text FROM vr2_dubbing_runs WHERE task_id=$1::uuid AND output_video_key=$2"
    " AND model_status='succeeded' ORDER BY created_at DESC LIMIT 1";
static const char pi_hist_sql[]=
    "WITH h AS MATERIALIZED (SELECT id,task_id,asset_id,COALESCE(source_asset_id,asset_id) AS source_asset_id,"
    " ffplayout_channel_id AS channel_id,status,relative_media_path,COALESCE(playout_path,relative_media_path) AS playout_path,"
    " transfer_mode,source_checksum,reason,created_at,updated_at FROM playout_asset_links"
    " WHERE asset_id=$1::uuid AND ffplayout_channel_id=$2::integer AND runtime_engine='python'),"
    " q AS MATERIALIZED (SELECT id,task_id,status,relative_media_path,source_checksum,"
    " CASE WHEN id IS NOT NULL AND task_id IS NOT NULL AND source_asset_id IS NOT NULL AND channel_id IS NOT NULL"
    " AND status IS NOT NULL AND relative_media_path IS NOT NULL AND playout_path IS NOT NULL AND source_checksum IS NOT NULL"
    " AND created_at IS NOT NULL AND updated_at IS NOT NULL AND " PI_DATE_OK("created_at") " AND " PI_DATE_OK("updated_at")
    " THEN json_build_object('id',id,'task_id',task_id,'asset_id',asset_id,'source_asset_id',source_asset_id,"
    " 'channel_id',channel_id,'status',status,'relative_media_path',relative_media_path,'playout_path',playout_path,"
    " 'transfer_mode',transfer_mode,'source_checksum',source_checksum,'reason',reason,'created_at'," PI_UTC("created_at")
    " ,'updated_at'," PI_UTC("updated_at") ")::text END AS dto FROM h)"
    " SELECT id::text,task_id::text,status,relative_media_path,source_checksum,"
    " CASE WHEN octet_length(dto)<=16384 THEN dto END FROM q";
static bool pi_candidate(vr_db_transaction *tx,vr_playout_import_owner *o,vr_playout_import_result *out,vr_error *e){
    vr_db_result *r=NULL;bool ok=false;char id[37]={0},task[37],kind[64];
    if(!vr_db_transaction_query(tx,pi_task_sql,1,(const char *const[]){o->task_id},&r,e)||!pi_rows(r,1,1))goto done;
    if(!vr_db_result_rows(r)){char message[64];(void)snprintf(message,sizeof(message),"task %s",o->task_id);pi_reject(out,404,e,message);goto done;}
    const char *valid=vr_db_result_value(r,0,0,NULL);if(!valid||strcmp(valid,"t"))goto done;
    vr_db_result_free(r);r=NULL;
    uint8_t part=o->has_part?o->part:1U;
    if(part!=1U&&part!=2U){pi_reject(out,400,e,"only P1 and P2 can be imported");goto done;}
    const char *expected=part==1U?"video_final":"video_dubbed";
    if(o->has_asset)memcpy(id,o->asset_id,sizeof(id));
    else{
        if(!vr_db_transaction_query(tx,
            "SELECT id::text FROM assets WHERE task_id=$1::uuid AND kind=$2::asset_kind ORDER BY created_at DESC LIMIT 1",
            2,(const char *const[]){o->task_id,expected},&r,e)||!pi_rows(r,1,1))goto done;
        if(!vr_db_result_rows(r)){pi_reject(out,404,e,part==1U?"video P1 has not been rendered":"video P2 has not been rendered");goto done;}
        if(!pi_copy(r,0,id,sizeof(id))||!pi_uuid(id))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!vr_db_transaction_query(tx,pi_asset_sql,1,(const char *const[]){id},&r,e)||!pi_rows(r,5,1))goto done;
    if(!vr_db_result_rows(r)){pi_reject(out,404,e,"asset not found");goto done;}
    valid=vr_db_result_value(r,0,4,NULL);
    if(!valid||strcmp(valid,"t")||!pi_copy(r,0,o->selected_asset,sizeof(o->selected_asset))||
       !pi_copy(r,1,task,sizeof(task))||!pi_copy(r,2,kind,sizeof(kind))||
       !pi_copy(r,3,o->source_key,sizeof(o->source_key))||strcmp(id,o->selected_asset)||!pi_uuid(task))goto done;
    if(strcmp(task,o->task_id)){pi_reject(out,409,e,"asset does not belong to requested task");goto done;}
    if(strcmp(kind,"video_final")&&strcmp(kind,"video_dubbed")){pi_reject(out,400,e,"ffplayout requires a final video asset");goto done;}
    if(strcmp(kind,expected)){pi_reject(out,400,e,"playout part does not match asset kind");goto done;}
    vr_db_result_free(r);r=NULL;
    if(part==2U){
        if(!vr_db_transaction_query(tx,pi_p2_sql,2,(const char *const[]){o->task_id,o->source_key},&r,e)||!pi_rows(r,1,1))goto done;
        if(!vr_db_result_rows(r)){pi_reject(out,409,e,"P2 cannot enter playout before its matching YouDub run succeeds");goto done;}
        char job[37];if(!pi_copy(r,0,job,sizeof(job))||!pi_uuid(job))goto done;
    }
    if(!vr_storage_key_valid(o->source_key,strlen(o->source_key))){pi_reject(out,400,e,"invalid storage key");goto done;}
    ok=true;
done:
    vr_db_result_free(r);return ok;
}
static bool pi_recheck_asset(vr_db_transaction *tx,vr_playout_import_owner *o,vr_error *e){
    vr_db_result *r=NULL;const char *kind=o->has_part&&o->part==2U?"video_dubbed":"video_final";
    bool ok=vr_db_transaction_query(tx,
        "SELECT EXISTS(SELECT 1 FROM assets WHERE id=$1::uuid AND task_id=$2::uuid AND kind=($3::text)::asset_kind AND storage_key=$4)"
        " AND ($3::text<>'video_dubbed' OR EXISTS(SELECT 1 FROM vr2_dubbing_runs WHERE task_id=$2::uuid AND output_video_key=$4"
        " AND model_status='succeeded'))",4,(const char *const[]){o->selected_asset,o->task_id,kind,o->source_key},&r,e)&&
        pi_rows(r,1,1)&&vr_db_result_rows(r)==1;
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool pi_recheck_stage(vr_db_transaction *tx,vr_playout_import_owner *o,const char *channel,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT EXISTS(SELECT 1 FROM playout_asset_links WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND asset_id=$3::uuid AND source_asset_id=$3::uuid AND ffplayout_channel_id=$4::integer"
        " AND relative_media_path=$5 AND playout_path=$6 AND source_checksum=$7 AND runtime_engine='rust-v2' AND status='staging')",
        7,(const char *const[]){o->expected_id,o->task_id,o->selected_asset,channel,o->relative,o->absolute,o->source_sha},
        &r,e)&&pi_rows(r,1,1)&&vr_db_result_rows(r)==1;
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
/* Actual original staging INSERT; no transfer, reference register or READY.
 * Root/path helpers are real existing C implementations, but create=false:
 * missing directory or unsafe leaf remains held before any file effect. */
bool vr_playout_v2_import_stage(vr_playout_import_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    vr_playout_import_result *out,vr_error *e){
    if(!pi_authority(o)){if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout import not qualified");return false;}
    if(!o||!db||!e||!out||out->state!=VR_PLAYOUT_IMPORT_HELD||out->status||out->link_id[0]||
       !pi_current(o,db,cancel)||atomic_load(&o->cancel_bound)||atomic_load(&o->attempt_bound)||
       atomic_load(&o->attempted)||atomic_load(&o->acknowledged)||!pi_uuid(o->task_id)||
       (o->has_asset&&!pi_uuid(o->asset_id))||!pi_name(o->database)||!pi_name(o->role)||
       !pi_system(o->system_id)||o->marker[64]||!pi_atom(o->marker,64,"0123456789abcdef")||
       !pi_path(o->storage_root)||!pi_path(o->playout_root)||!o->storage_mount||!o->playout_mount||!o->proc_mount||
       (o->storage_dev==o->playout_dev&&o->storage_ino==o->playout_ino)||
       (o->has_title&&(o->title_length>PI_TITLE_CAP||o->title[o->title_length]||memchr(o->title,0,o->title_length)))||
       (!o->has_title&&o->title_length)){
        if(e)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid native playout import owner");
        return false;
    }
    bool expected=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&expected,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"native playout import already consumed");return false;
    }
    o->cancel_identity=cancel;atomic_store(&o->cancel_bound,true);vr_error_clear(e);
    if(o->channel<1||o->channel>100000)return pi_reject(out,400,e,"ffplayout channel ID out of range");
    char channel[16];(void)snprintf(channel,sizeof(channel),"%d",(int)o->channel);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    pi_files f={o,db,cancel,-1,-1};int source=-1;
    playout_destination d={-1,{0}};char canonical[PATH_MAX];
    char *title=NULL;size_t title_len=0;bool ok=false,exists=false,closed=true;
    if(!pi_begin(db,o,cancel,&tx,true,e)||!pi_candidate(tx,o,out,e))goto done;
    if(!pi_fence(tx,o,db,cancel,e))goto done;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    /* No mkdir, link, copy, unlink or transfer. Roots must already exist. */
    if(!pi_current(o,db,cancel))goto done;
    f.storage_fd=pi_open_root(o,o->storage_root,o->storage_dev,o->storage_ino,o->storage_mount,e);
    if(f.storage_fd<0)goto done;
    f.root_fd=pi_open_root(o,o->playout_root,o->playout_dev,o->playout_ino,o->playout_mount,e);
    if(f.root_fd<0||!pi_files_current(&f))goto done;
    memcpy(canonical,o->playout_root,strlen(o->playout_root)+1U);
    source=pi_open_source(&f,&o->source_size,e);
    if(source<0||fstat(source,&o->source_identity)||!S_ISREG(o->source_identity.st_mode))goto done;
    if(!o->source_size||o->source_size>VR_PLAYOUT_VIDEO_MAX_BYTES){
        pi_reject(out,400,e,"ffplayout source video size invalid");goto done;
    }
    uint64_t hashed=0;
    if(!vr_storage_fd_sha256_controlled(source,o->source_sha,&hashed,pi_digest_guard,&f,e)||
       hashed!=o->source_size||!pi_source_current(&f,source,&o->source_identity,e))goto done;
    if(!pi_begin(db,o,cancel,&tx,true,e)||!vr_db_transaction_query(tx,pi_hist_sql,2,
       (const char *const[]){o->selected_asset,channel},&r,e)||!pi_rows(r,6,1))goto done;
    if(vr_db_result_rows(r)==1){
        char hist_task[37],hist_status[32],hist_sha[65];
        if(!pi_copy(r,0,o->historical_id,sizeof(o->historical_id))||!pi_uuid(o->historical_id)||
           !pi_copy(r,1,hist_task,sizeof(hist_task))||!pi_copy(r,2,hist_status,sizeof(hist_status))||
           !pi_copy(r,3,o->relative,sizeof(o->relative))||!pi_copy(r,4,hist_sha,sizeof(hist_sha))||
           !pi_copy(r,5,o->historical_row,sizeof(o->historical_row)))goto done;
        if(strcmp(hist_task,o->task_id)||strcmp(hist_sha,o->source_sha)||strcmp(hist_status,"ready")){
            pi_reject(out,409,e,"historical playout identity changed");goto done;
        }
        if(!pi_open_dest(o,f.root_fd,o->relative,&d,&exists,e)||
           !pi_capture_dest(o,&d,exists)||!pi_source_current(&f,source,&o->source_identity,e)||
           !pi_reopen_dest(&f,&d,e)||!pi_fence(tx,o,db,cancel,e))goto done;
        int n=snprintf(o->absolute,sizeof(o->absolute),"%s/%s",canonical,o->relative);
        if(n<=0||(size_t)n>=sizeof(o->absolute))goto done;
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
        o->historical=true;atomic_store(&o->attempt_bound,true);
        out->state=VR_PLAYOUT_IMPORT_HISTORICAL_TRANSFER_HELD;memcpy(out->link_id,o->historical_id,37U);
        goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!pi_fence(tx,o,db,cancel,e))goto done;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    bool blank_title=true;
    if(o->has_title&&!pi_blank(o->title,o->title_length,&blank_title))goto done;
    if(o->has_title&&!blank_title){
        title_len=o->title_length;title=malloc(title_len+1U);
        if(!title)goto done;memcpy(title,o->title,title_len+1U);
    }else{
        /* Existing V1 title helper performs this exact lookup. Native
         * preserve DB identity by running same SQL inside a fenced RO TX. */
        char title_key[64];int n=snprintf(title_key,sizeof(title_key),"task.title.%s",o->task_id);
        if(n<=0||(size_t)n>=sizeof(title_key)||!pi_begin(db,o,cancel,&tx,true,e)||
           !vr_db_transaction_query(tx,
           "SELECT COALESCE((SELECT COALESCE(NULLIF(trim(value_json->>'translated_title'),''),"
           " NULLIF(trim(value_json->>'source_title'),''),'') FROM app_settings WHERE key=$1),'')",
           1,(const char *const[]){title_key},&r,e)||!pi_rows(r,1,1)||vr_db_result_rows(r)!=1)goto done;
        const char *v=vr_db_result_value(r,0,0,&title_len);
        if(!v||title_len>PI_TITLE_CAP||memchr(v,0,title_len))goto done;
        title=malloc(title_len+1U);if(!title)goto done;
        memcpy(title,v,title_len);title[title_len]=0;
        vr_db_result_free(r);r=NULL;
        if(!pi_fence(tx,o,db,cancel,e))goto done;
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    }
    char filename[VR_PLAYOUT_FILENAME_LIMIT+1U],ext[5],candidate[VR_PLAYOUT_FILENAME_LIMIT+1U];
    if(!pi_filename(title,title_len,o->source_key,o->selected_asset,filename,ext,e)||
       !pi_begin(db,o,cancel,&tx,false,e)||
       !pi_command(tx,"SELECT pg_advisory_xact_lock(hashtextextended('videoroll:playout:filename',0))",e)||
       !vr_db_transaction_query(tx,
       "SELECT relative_media_path,source_checksum,runtime_engine,id::text FROM playout_asset_links"
       " WHERE asset_id=$1::uuid AND ffplayout_channel_id=$2::integer",
       2,(const char *const[]){o->selected_asset,channel},&r,e)||!pi_rows(r,4,1))goto done;
    if(vr_db_result_rows(r)==1){
        char sha[65],engine[32];
        if(!pi_copy(r,0,o->relative,sizeof(o->relative))||!pi_copy(r,1,sha,sizeof(sha))||
           !pi_copy(r,2,engine,sizeof(engine))||!pi_copy(r,3,o->previous_id,sizeof(o->previous_id))||
           !pi_uuid(o->previous_id))goto done;
        if(strcmp(engine,"rust-v2")||strcmp(sha,o->source_sha)){
            pi_reject(out,409,e,"historical or changed playout link requires reconciliation");goto done;
        }
        if(!pi_open_dest(o,f.root_fd,o->relative,&d,&exists,e))goto done;
    }else{
        vr_db_result_free(r);r=NULL;bool chosen=false;
        for(unsigned variant=0;variant<3U;variant++){
            if(!collision_name(filename,o->selected_asset,variant,candidate,e))goto done;
            int n=snprintf(o->relative,sizeof(o->relative),"VideoRoll/%s",candidate);
            if(n<=0||(size_t)n>=sizeof(o->relative)||!pi_fence(tx,o,db,cancel,e)||
               !vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM playout_asset_links WHERE relative_media_path=$1)",
                1,(const char *const[]){o->relative},&r,e)||!pi_rows(r,1,1)||vr_db_result_rows(r)!=1)goto done;
            const char *occupied=vr_db_result_value(r,0,0,NULL);
            if(!occupied||(strcmp(occupied,"t")&&strcmp(occupied,"f")))goto done;
            bool used=!strcmp(occupied,"t");vr_db_result_free(r);r=NULL;if(used)continue;
            if(!pi_open_dest(o,f.root_fd,o->relative,&d,&exists,e))goto done;
            if(exists){if(!pi_close(o,&d.directory))goto done;continue;}
            chosen=true;break;
        }
        if(!chosen){pi_reject(out,409,e,"cannot allocate unique playout filename");goto done;}
    }
    vr_db_result_free(r);r=NULL;
    int n=snprintf(o->absolute,sizeof(o->absolute),"%s/%s",canonical,o->relative);
    if(n<=0||(size_t)n>=sizeof(o->absolute)||!pi_capture_dest(o,&d,exists)||!pi_new_uuid(o->proposed_id)||
       !pi_recheck_asset(tx,o,e)||!pi_source_current(&f,source,&o->source_identity,e)||
       !pi_reopen_dest(&f,&d,e)||!pi_fence(tx,o,db,cancel,e))goto done;
    memcpy(o->expected_id,o->previous_id[0]?o->previous_id:o->proposed_id,37U);
    atomic_store(&o->attempt_bound,true); /* exact attempt evidence before DML */
    if(!pi_current(o,db,cancel))goto done;
    atomic_store(&o->attempted,true);
    if(!vr_db_transaction_query(tx,
        "INSERT INTO playout_asset_links(id,task_id,asset_id,source_asset_id,ffplayout_channel_id,"
        "relative_media_path,playout_path,source_checksum,runtime_engine,status)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,$3::uuid,$4::integer,$5,$6,$7,'rust-v2','staging')"
        " ON CONFLICT(asset_id,ffplayout_channel_id) DO UPDATE SET asset_id=EXCLUDED.asset_id,status='staging',updated_at=now()"
        " WHERE playout_asset_links.runtime_engine='rust-v2' RETURNING id::text,status,source_checksum,playout_path",
        7,(const char *const[]){o->proposed_id,o->task_id,o->selected_asset,channel,o->relative,o->absolute,o->source_sha},
        &r,e)||!pi_rows(r,4,1)||vr_db_result_rows(r)!=1)goto done;
    char id[37],status[32],sha[65],path[sizeof(o->absolute)];
    if(!pi_copy(r,0,id,sizeof(id))||!pi_copy(r,1,status,sizeof(status))||!pi_copy(r,2,sha,sizeof(sha))||
       !pi_copy(r,3,path,sizeof(path))||strcmp(id,o->expected_id)||strcmp(status,"staging")||
       strcmp(sha,o->source_sha)||strcmp(path,o->absolute)||
       !pi_recheck_stage(tx,o,channel,e)||!pi_recheck_asset(tx,o,e)||
       !pi_source_current(&f,source,&o->source_identity,e)||
       !pi_reopen_dest(&f,&d,e)||!pi_fence(tx,o,db,cancel,e))goto done;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    memcpy(o->ack_id,id,37U);atomic_store(&o->acknowledged,true);
    memcpy(out->link_id,id,37U);out->state=VR_PLAYOUT_IMPORT_STAGE_ACK_HELD;
done:
    vr_db_result_free(r);free(title);
    if(tx)vr_db_transaction_rollback(tx);
    if(!pi_close(o,&d.directory))closed=false;
    if(!pi_close(o,&source))closed=false;
    if(!pi_close(o,&f.root_fd))closed=false;
    if(!pi_close(o,&f.storage_fd))closed=false;
    if(!closed)atomic_store(&o->tainted,true);
    if(atomic_load(&o->attempted)&&!atomic_load(&o->acknowledged)){
        atomic_store(&o->tainted,true);out->state=VR_PLAYOUT_IMPORT_STAGE_UNKNOWN;out->status=0;
    }
    /* Even ACK / historical identity means transfer held, not success.
     * Late owner/close/cancel uncertainty cannot erase an ACK. */
    if(out->state==VR_PLAYOUT_IMPORT_REJECTED&&pi_current(o,db,cancel))ok=true;
    else if(out->state==VR_PLAYOUT_IMPORT_REJECTED){out->state=VR_PLAYOUT_IMPORT_HELD;out->status=0;}
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native playout import transfer held");
    return ok;
}
