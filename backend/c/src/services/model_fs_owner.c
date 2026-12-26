#define _GNU_SOURCE
#include "videoroll/model_fs_owner.h"
#include "model_fs_journal_private.h"
#if defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
#include "videoroll/crypto.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <linux/fs.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define LOCK_LEAF ".vr-model-writer.lock"
#define JOURNAL_LEAF ".vr-model-journal-active"
#define JOURNAL_TMP ".vr-model-journal-tmp"
#define PATH_CAP 4096U
#define DEPTH_CAP 50U
#define WALK_CAP 100000U
#define IO_CAP (1024U*1024U)
#define SIZE_CAP UINT64_C(549755813888)
typedef struct {int fd;struct stat st;char leaf[256];} token;
struct vr_model_fs_owner {
    int parent,root,lock,file_parent,file,spool_write,spool_read;
    struct stat parent_st,root_st,lock_st,file_st,spool_st;
    uint64_t mount,written,spool_bytes;
    char spool_leaf[256];bool spool_sealed;
    char root_leaf[256],name[97],file_leaf[256];
    token prior,stage,backup,installed;
    bool probed,prior_exists,promoted,poisoned,exclusive;
    /* Journal is durable evidence, not authority to replay an orphan.
     * One operation under this exact EX root owns both reserved leaves. */
    bool journal_active;
    unsigned journal_kind,journal_seq;
    vr_model_delete_journal_phase delete_phase;
    int journal_fd,journal_uncertain_fd,journal_errno;
    struct stat journal_st,journal_original,journal_new,journal_quarantine_st;
    char journal_id[33],journal_stage[256],journal_backup[256],journal_quarantine[256];
    unsigned char journal_digest[32],journal_hash[32];
    int64_t deadline;
    const atomic_bool *cancel;
};
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool alive(vr_model_fs_owner *o,bool cleanup){
    int64_t n=now_ms();
    return o&&!o->poisoned&&n>=0&&(cleanup||n<o->deadline)&&
        (cleanup||!o->cancel||!atomic_load(o->cancel));
}
static bool identity(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool mount_id(int fd,uint64_t expect){
    struct statx st={0};
    return !statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&st)&&
        (st.stx_mask&STATX_MNT_ID)&&st.stx_mnt_id==expect;
}
static bool leaf(const char *s,size_t max){
    if(!s)return false;
    size_t n=strnlen(s,max+1U);
    if(!n||n>max||!strcmp(s,".")||!strcmp(s,".."))return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='/'||c=='\\'||c<32U||c==127U)return false;
    }
    return true;
}
static bool model_name(const char *s){
    if(!leaf(s,96U)||s[0]=='.')return false; /* conservative hidden-name hold */
    for(const unsigned char *p=(const unsigned char*)s;*p;++p)
        if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||
            *p=='-'||*p=='_'||*p=='.'))return false;
    return true;
}
static int guarded(int parent,const char *name,uint64_t flags,mode_t mode){
#ifdef SYS_openat2
    struct open_how h={.flags=flags,.mode=mode,
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_XDEV|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    return (int)syscall(SYS_openat2,parent,name,&h,sizeof(h));
#else
    (void)parent;(void)name;(void)flags;(void)mode;errno=ENOSYS;return -1;
#endif
}
static bool named(int parent,const char *name,int fd,const struct stat *expected,uint64_t mount){
    struct stat a,b;
    int check=guarded(parent,name,O_PATH|O_NOFOLLOW|O_CLOEXEC,0);
    bool ok=check>=0&&!fstat(fd,&a)&&!fstat(check,&b)&&identity(&a,expected)&&identity(&b,expected)&&
        mount_id(fd,mount)&&mount_id(check,mount);
    if(check>=0)close(check);
    return ok;
}
static bool dir_ok(const struct stat *s){
    return S_ISDIR(s->st_mode)&&s->st_uid==geteuid()&&!(s->st_mode&0022U);
}
static bool reg_ok(const struct stat *s){
    return S_ISREG(s->st_mode)&&s->st_uid==geteuid()&&s->st_nlink==1&&!(s->st_mode&0022U);
}
static bool lock_ok(const struct stat *s){return reg_ok(s)&&(s->st_mode&0777U)==0600U;}
static bool owner_check(vr_model_fs_owner *o,bool cleanup){
    if(!alive(o,cleanup))return false;
    struct stat p,l;
    return !fstat(o->parent,&p)&&identity(&p,&o->parent_st)&&mount_id(o->parent,o->mount)&&
        named(o->parent,o->root_leaf,o->root,&o->root_st,o->mount)&&
        !fstat(o->lock,&l)&&lock_ok(&l)&&identity(&l,&o->lock_st)&&
        named(o->root,LOCK_LEAF,o->lock,&o->lock_st,o->mount);
}
static vr_model_fs_result unknown(vr_model_fs_owner *o){if(o)o->poisoned=true;return VR_MODEL_FS_UNCERTAIN;}
static vr_model_fs_result pre(vr_model_fs_owner *o,bool cleanup){
    if(!o)return VR_MODEL_FS_HELD;
    if(o->poisoned)return VR_MODEL_FS_UNCERTAIN;
    if(!alive(o,cleanup))return VR_MODEL_FS_HELD;
    return owner_check(o,cleanup)?VR_MODEL_FS_OK:unknown(o);
}
static bool absent(int parent,const char *name){
    struct stat st;return fstatat(parent,name,&st,AT_SYMLINK_NOFOLLOW)<0&&errno==ENOENT;
}
static bool token_ok(vr_model_fs_owner *o,token *t){
    return t->fd>=0&&named(o->root,t->leaf,t->fd,&t->st,o->mount);
}
static void init_token(token *t){memset(t,0,sizeof(*t));t->fd=-1;}
static bool init_named_token(vr_model_fs_owner *o,token *t,const char *name){
    t->fd=guarded(o->root,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
    if(t->fd<0)return false;
    memcpy(t->leaf,name,strlen(name)+1U);
    return !fstat(t->fd,&t->st)&&dir_ok(&t->st)&&token_ok(o,t);
}
static bool random_leaf(const char *prefix,char out[256]){
    unsigned char random[16];static const char h[]="0123456789abcdef";
    if(!vr_crypto_random_bytes(random,sizeof(random)))return false;
    size_t n=strlen(prefix);memcpy(out,prefix,n);
    for(size_t i=0;i<sizeof(random);++i){out[n++]=h[random[i]>>4U];out[n++]=h[random[i]&15U];}
    out[n]=0;return true;
}
static bool close_once(int *fd){
    if(*fd<0)return true;
    int n=*fd;*fd=-1;return close(n)==0; /* Linux close never retried */
}
/* Exact owned journal record proof, including one close acknowledgement.
 * The common named() helper predates journal close tracking. */
static bool journal_named(vr_model_fs_owner *o,const char *name,const struct stat *expected,const unsigned char hash[32]){
    /* Pin metadata first; never open an unexpected device/FIFO to read
     * journal contents. The cooperative EX lock excludes other writers. */
    int pin=guarded(o->root,name,O_PATH|O_NOFOLLOW|O_CLOEXEC,0),fd=-1;
    if(pin<0)return false;
    struct stat actual,read_st;
    bool ok=!fstat(pin,&actual)&&reg_ok(&actual)&&(actual.st_mode&0777U)==0600U&&
        identity(&actual,expected)&&actual.st_size==expected->st_size&&
        actual.st_mtim.tv_sec==expected->st_mtim.tv_sec&&actual.st_mtim.tv_nsec==expected->st_mtim.tv_nsec&&
        actual.st_ctim.tv_sec==expected->st_ctim.tv_sec&&actual.st_ctim.tv_nsec==expected->st_ctim.tv_nsec&&mount_id(pin,o->mount)&&
        actual.st_size>0&&actual.st_size<=2048;
    if(ok){
        fd=guarded(o->root,name,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC,0);
        ok=fd>=0&&!fstat(fd,&read_st)&&identity(&read_st,&actual)&&read_st.st_size==actual.st_size&&
           read_st.st_mtim.tv_sec==actual.st_mtim.tv_sec&&read_st.st_mtim.tv_nsec==actual.st_mtim.tv_nsec&&
           read_st.st_ctim.tv_sec==actual.st_ctim.tv_sec&&read_st.st_ctim.tv_nsec==actual.st_ctim.tv_nsec&&mount_id(fd,o->mount);
    }
    if(ok){
        unsigned char bytes[2048],digest[32];size_t length=(size_t)actual.st_size,at=0;
        while(at<length){
            ssize_t n=pread(fd,bytes+at,length-at,(off_t)at);
            if(n<0&&errno==EINTR)continue;
            if(n<=0){ok=false;break;}at+=(size_t)n;
        }
        struct stat after;
        ok=ok&&vr_crypto_sha256(bytes,length,digest)&&!memcmp(digest,hash,32U)&&
            !fstat(fd,&after)&&identity(&after,&actual)&&after.st_size==actual.st_size&&
            after.st_mtim.tv_sec==actual.st_mtim.tv_sec&&after.st_mtim.tv_nsec==actual.st_mtim.tv_nsec&&
            after.st_ctim.tv_sec==actual.st_ctim.tv_sec&&after.st_ctim.tv_nsec==actual.st_ctim.tv_nsec;
    }
    int owned=fd;
    if(!close_once(&fd)){if(o->journal_uncertain_fd<0){o->journal_uncertain_fd=owned;o->journal_errno=errno;}ok=false;}
    owned=pin;
    if(!close_once(&pin)){if(o->journal_uncertain_fd<0){o->journal_uncertain_fd=owned;o->journal_errno=errno;}ok=false;}
    return ok;
}
static bool journal_begin(vr_model_fs_owner *o,unsigned kind){
    if(!o->exclusive||o->journal_kind||o->journal_active||o->journal_fd>=0||
       !owner_check(o,false)||!absent(o->root,JOURNAL_LEAF)||!absent(o->root,JOURNAL_TMP))return false;
    char id[256];if(!random_leaf("",id))return false;
    memcpy(o->journal_id,id,33U);o->journal_kind=kind;return true;
}
static bool journal_write(vr_model_fs_owner *o,const char *phase,bool cleanup){
    if(!o->exclusive||!o->journal_kind||o->journal_seq==UINT32_MAX||o->journal_fd>=0||
       !owner_check(o,cleanup)||!absent(o->root,JOURNAL_TMP)||
       (o->journal_active?!journal_named(o,JOURNAL_LEAF,&o->journal_st,o->journal_hash):!absent(o->root,JOURNAL_LEAF)))return false;
    static const char hex[]="0123456789abcdef";char fingerprint[65];
    for(size_t i=0;i<32U;++i){fingerprint[2*i]=hex[o->journal_digest[i]>>4];fingerprint[2*i+1]=hex[o->journal_digest[i]&15U];}
    fingerprint[64]=0;
    char body[2048];unsigned seq=o->journal_seq+1U;
    int n=snprintf(body,sizeof(body),"version=1\noperation=%s\nsequence=%u\nkind=%s\nphase=%s\n"
        "anchor_dev=%" PRIu64 "\nanchor_ino=%" PRIu64 "\nroot_dev=%" PRIu64 "\nroot_ino=%" PRIu64 "\nmount=%" PRIu64 "\n"
        "lock_dev=%" PRIu64 "\nlock_ino=%" PRIu64 "\nmodel=%s\nstage=%s\nbackup=%s\nquarantine=%s\n"
        "original_dev=%" PRIu64 "\noriginal_ino=%" PRIu64 "\nnew_dev=%" PRIu64 "\nnew_ino=%" PRIu64 "\n"
        "quarantine_dev=%" PRIu64 "\nquarantine_ino=%" PRIu64 "\nfingerprint=%s\n",
        o->journal_id,seq,o->journal_kind==1U?"staged":"delete",phase,
        (uint64_t)o->parent_st.st_dev,(uint64_t)o->parent_st.st_ino,(uint64_t)o->root_st.st_dev,(uint64_t)o->root_st.st_ino,o->mount,
        (uint64_t)o->lock_st.st_dev,(uint64_t)o->lock_st.st_ino,o->name,
        o->journal_stage,o->journal_backup,o->journal_quarantine,
        (uint64_t)o->journal_original.st_dev,(uint64_t)o->journal_original.st_ino,(uint64_t)o->journal_new.st_dev,(uint64_t)o->journal_new.st_ino,
        (uint64_t)o->journal_quarantine_st.st_dev,(uint64_t)o->journal_quarantine_st.st_ino,fingerprint);
    unsigned char hash[32];
    if(n<=0||(size_t)n>=sizeof(body)||!vr_crypto_sha256((const unsigned char*)body,(size_t)n,hash))return false;
    o->journal_fd=guarded(o->root,JOURNAL_TMP,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(o->journal_fd<0)return false;
    size_t at=0;
    while(at<(size_t)n){
        ssize_t wrote=write(o->journal_fd,body+at,(size_t)n-at);
        if(wrote<0&&errno==EINTR)continue;
        if(wrote<=0)return false;
        at+=(size_t)wrote;
    }
    struct stat temp;
    if(fsync(o->journal_fd)||fstat(o->journal_fd,&temp)||!reg_ok(&temp)||(temp.st_mode&0777U)!=0600U||
       temp.st_size!=n||!journal_named(o,JOURNAL_TMP,&temp,hash)||!owner_check(o,cleanup))return false;
    /* The exclusive cooperative writer domain is required: only replace
     * our exact previous journal inode. First installation never replaces. */
    if(o->journal_active){
        if(!journal_named(o,JOURNAL_LEAF,&o->journal_st,o->journal_hash)||renameat(o->root,JOURNAL_TMP,o->root,JOURNAL_LEAF))return false;
    }else{
#ifdef SYS_renameat2
        if(syscall(SYS_renameat2,o->root,JOURNAL_TMP,o->root,JOURNAL_LEAF,RENAME_NOREPLACE))return false;
#else
        return false;
#endif
    }
    struct stat installed;
    if(fstat(o->journal_fd,&installed)||!identity(&temp,&installed)||installed.st_size!=temp.st_size||
       !journal_named(o,JOURNAL_LEAF,&installed,hash)||!absent(o->root,JOURNAL_TMP)||fsync(o->root)||
       !owner_check(o,cleanup))return false;
    int fd=o->journal_fd;
    if(!close_once(&o->journal_fd)){o->journal_uncertain_fd=fd;o->journal_errno=errno;return false;}
    o->journal_st=installed;memcpy(o->journal_hash,hash,sizeof(hash));o->journal_active=true;o->journal_seq=seq;
    return true;
}
static bool journal_destination(vr_model_fs_owner *o,const struct stat *expected){
    if(!expected)return absent(o->root,o->name);
    int fd=guarded(o->root,o->name,O_PATH|O_NOFOLLOW|O_CLOEXEC,0);
    if(fd<0)return false;
    struct stat st;
    bool ok=!fstat(fd,&st)&&dir_ok(&st)&&identity(&st,expected)&&mount_id(fd,o->mount);
    int owned=fd;
    if(!close_once(&fd)){if(o->journal_uncertain_fd<0){o->journal_uncertain_fd=owned;o->journal_errno=errno;}ok=false;}
    return ok;
}
static bool journal_terminal_namespace(vr_model_fs_owner *o){
    if(o->journal_kind==1U){
        if(!o->journal_stage[0]||!absent(o->root,o->journal_stage)||
           (o->journal_backup[0]&&!absent(o->root,o->journal_backup)))return false;
        return journal_destination(o,o->promoted?&o->journal_new:o->prior_exists?&o->journal_original:NULL);
    }
    if(o->journal_kind==2U){
        if(!o->journal_quarantine[0]||!absent(o->root,o->journal_quarantine))return false;
        if(o->delete_phase==VR_MODEL_DEL_REMOVED)return journal_destination(o,NULL);
        if(o->delete_phase==VR_MODEL_DEL_RESTORED)return journal_destination(o,&o->journal_original);
    }
    return false;
}
static bool journal_finish(vr_model_fs_owner *o){
    if(!o->journal_kind)return true;
    if(!o->journal_active||o->journal_fd>=0||!owner_check(o,true)||!journal_terminal_namespace(o))return false;
    if(!journal_write(o,"finished",true)||!journal_named(o,JOURNAL_LEAF,&o->journal_st,o->journal_hash)||
       !owner_check(o,true)||!journal_terminal_namespace(o)||unlinkat(o->root,JOURNAL_LEAF,0)||fsync(o->root)||
       !absent(o->root,JOURNAL_LEAF)||!absent(o->root,JOURNAL_TMP)||!owner_check(o,true))return false;
    o->journal_active=false;o->journal_kind=0;
    return true;
}
/* Only delete's already held exclusive owner may publish its phases.
 * The actual pinned original/quarantine are verified against phase names;
 * never adopt a preexisting journal or operate on an arbitrary path. */
vr_model_fs_result vr_model_fs_delete_journal(vr_model_fs_owner *o,
    vr_model_delete_journal_phase phase,const char *q,int original,int quarantine,const unsigned char digest[32]){
    const bool restore=phase==VR_MODEL_DEL_RESTORE_INTENT||phase==VR_MODEL_DEL_RESTORED;
    vr_model_fs_result g=pre(o,restore);if(g!=VR_MODEL_FS_OK)return g;
    if(!o->exclusive||!q||strlen(q)!=40U||strncmp(q,".vr-del-",8U)||
       strspn(q+8,"0123456789abcdef")!=32U||original<0||!digest)return VR_MODEL_FS_HELD;
    struct stat src,qs;
    if(fstat(original,&src)||!S_ISDIR(src.st_mode)||!mount_id(original,o->mount))return unknown(o);
    const char *label=NULL;
    if(phase==VR_MODEL_DEL_INTENT){
        if(!dir_ok(&src)||!named(o->root,o->name,original,&src,o->mount)||!absent(o->root,q)||
           !journal_begin(o,2U))return unknown(o);
        memcpy(o->journal_quarantine,q,41U);o->journal_original=src;memcpy(o->journal_digest,digest,32U);
        label="delete-quarantine-intent";
    }else{
        if(o->journal_kind!=2U||!o->journal_active||strcmp(o->journal_quarantine,q)||
           !identity(&src,&o->journal_original)||memcmp(o->journal_digest,digest,32U)||quarantine<0||
           fstat(quarantine,&qs)||!S_ISDIR(qs.st_mode)||!mount_id(quarantine,o->mount))return unknown(o);
        if(phase==VR_MODEL_DEL_QUARANTINE){
            if(o->delete_phase!=VR_MODEL_DEL_INTENT||!dir_ok(&qs)||
               !named(o->root,q,quarantine,&qs,o->mount)||!named(o->root,o->name,original,&src,o->mount))return unknown(o);
            o->journal_quarantine_st=qs;label="delete-quarantine";
        }else{
            if(!identity(&qs,&o->journal_quarantine_st))return unknown(o);
            if(phase==VR_MODEL_DEL_MOVE_INTENT){
                if(o->delete_phase!=VR_MODEL_DEL_QUARANTINE||!named(o->root,o->name,original,&src,o->mount)||
                   !named(o->root,q,quarantine,&qs,o->mount)||!absent(quarantine,"model"))return unknown(o);
                label="delete-move-intent";
            }else if(phase==VR_MODEL_DEL_MOVED||phase==VR_MODEL_DEL_ERASE_INTENT||phase==VR_MODEL_DEL_RESTORE_INTENT){
                if(!named(o->root,q,quarantine,&qs,o->mount)||!named(quarantine,"model",original,&src,o->mount)||
                   !absent(o->root,o->name))return unknown(o);
                if(phase==VR_MODEL_DEL_MOVED&&o->delete_phase==VR_MODEL_DEL_MOVE_INTENT)label="delete-moved";
                if(phase==VR_MODEL_DEL_ERASE_INTENT&&o->delete_phase==VR_MODEL_DEL_MOVED)label="delete-erase-intent";
                if(phase==VR_MODEL_DEL_RESTORE_INTENT&&o->delete_phase==VR_MODEL_DEL_MOVED)label="delete-restore-intent";
            }else if(phase==VR_MODEL_DEL_REMOVED&&o->delete_phase==VR_MODEL_DEL_ERASE_INTENT){
                if(!absent(o->root,q)||!absent(o->root,o->name))return unknown(o);
                label="delete-removed";
            }else if(phase==VR_MODEL_DEL_RESTORED&&o->delete_phase==VR_MODEL_DEL_RESTORE_INTENT){
                if(!absent(o->root,q)||!named(o->root,o->name,original,&src,o->mount))return unknown(o);
                label="delete-restored";
            }
        }
    }
    if(!label||!journal_write(o,label,restore))return unknown(o);
    o->delete_phase=phase;return VR_MODEL_FS_OK;
}
static void free_unlocked(vr_model_fs_owner *o){
    if(!o)return;
    (void)close_once(&o->lock);(void)close_once(&o->root);(void)close_once(&o->parent);free(o);
}
static vr_model_fs_result acquire_lock(const vr_model_fs_root_proof *p,const char *name,bool owner,
    bool shared,int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **out){
    const char *gate=shared?NULL:getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    int64_t n=now_ms();
    if(!out||*out||!p||!owner||!p->exclusive_all_writers_and_active_model_users||
       (!shared&&(!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))))||!model_name(name)||!leaf(p->root_leaf,255U)||
       n<0||n>=deadline||(cancel&&atomic_load(cancel)))return VR_MODEL_FS_HELD;
    vr_model_fs_owner *o=calloc(1,sizeof(*o));if(!o)return VR_MODEL_FS_NO_EFFECT;
    o->parent=o->root=o->lock=o->file=o->file_parent=o->spool_write=o->spool_read=-1;
    o->journal_fd=o->journal_uncertain_fd=-1;o->exclusive=!shared;
    init_token(&o->prior);init_token(&o->stage);init_token(&o->backup);init_token(&o->installed);
    o->mount=p->root_mount;o->deadline=deadline;o->cancel=cancel;
    memcpy(o->root_leaf,p->root_leaf,strlen(p->root_leaf)+1U);memcpy(o->name,name,strlen(name)+1U);
    o->parent=fcntl(p->anchor_fd,F_DUPFD_CLOEXEC,0);o->root=fcntl(p->root_fd,F_DUPFD_CLOEXEC,0);
    if(o->parent<0||o->root<0||fstat(o->parent,&o->parent_st)||fstat(o->root,&o->root_st)||
       !S_ISDIR(o->parent_st.st_mode)||(o->parent_st.st_mode&0022U)||
       (o->parent_st.st_uid!=geteuid()&&o->parent_st.st_uid!=0)||
       !dir_ok(&o->root_st)||(o->root_st.st_mode&0777U)!=0700U||
       (uint64_t)o->parent_st.st_dev!=p->anchor_dev||(uint64_t)o->parent_st.st_ino!=p->anchor_ino||
       (uint64_t)o->root_st.st_dev!=p->root_dev||(uint64_t)o->root_st.st_ino!=p->root_ino||
       !mount_id(o->parent,o->mount)||!named(o->parent,o->root_leaf,o->root,&o->root_st,o->mount)){
        free_unlocked(o);return VR_MODEL_FS_HELD;
    }
    int lock_pin=guarded(o->root,LOCK_LEAF,O_PATH|O_NOFOLLOW|O_CLOEXEC,0);
    if(lock_pin<0||fstat(lock_pin,&o->lock_st)||!lock_ok(&o->lock_st)||
       (uint64_t)o->lock_st.st_dev!=p->lock_dev||(uint64_t)o->lock_st.st_ino!=p->lock_ino||
       !named(o->root,LOCK_LEAF,lock_pin,&o->lock_st,o->mount)){
        if(lock_pin>=0)close(lock_pin);
        free_unlocked(o);return VR_MODEL_FS_HELD;
    }
    o->lock=guarded(o->root,LOCK_LEAF,(shared?O_RDONLY:O_RDWR)|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0);
    bool lock_match=o->lock>=0&&named(o->root,LOCK_LEAF,o->lock,&o->lock_st,o->mount);
    close(lock_pin);
    if(!lock_match){free_unlocked(o);return VR_MODEL_FS_HELD;}
    if(flock(o->lock,(shared?LOCK_SH:LOCK_EX)|LOCK_NB)){
        int e=errno;free_unlocked(o);
        return e==EWOULDBLOCK||e==EAGAIN?VR_MODEL_FS_BUSY:VR_MODEL_FS_HELD;
    }
    *out=o;
    /* The exact SH/EX lock is now owned. No new lifecycle (including
     * a read-only model child) may enter while crash journal evidence
     * remains or cannot be proven absent. Only this owner's subsequent
     * journal phases may touch its own record; never adopt or sweep. */
    if(!owner_check(o,false)||!absent(o->root,JOURNAL_LEAF)||!absent(o->root,JOURNAL_TMP))return unknown(o);
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_acquire(const vr_model_fs_root_proof *p,const char *name,bool owner,
    int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **out){
    return acquire_lock(p,name,owner,false,deadline,cancel,out);
}
vr_model_fs_result vr_model_fs_verify(vr_model_fs_owner *o){return pre(o,false);}
void vr_model_fs_retain_uncertain(vr_model_fs_owner *o){if(o){o->poisoned=true;o->cancel=NULL;}}
vr_model_fs_result vr_model_fs_destination_probe(vr_model_fs_owner *o,bool *exists){
    if(exists)*exists=false;
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!exists||!o->probed)return VR_MODEL_FS_HELD;
    struct stat st;
    if(!fstatat(o->root,o->name,&st,AT_SYMLINK_NOFOLLOW)){*exists=true;return VR_MODEL_FS_OK;}
    return errno==ENOENT?VR_MODEL_FS_OK:unknown(o);
}
#define SPOOL_MAX UINT64_C(21474836480)
static bool upload_spool_authority(void){return false;} /* no private registered owner */
static bool spool_stamp(const struct stat *a,const struct stat *b){
    return identity(a,b)&&a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool spool_mode(const struct stat *s){return reg_ok(s)&&(s->st_mode&0777U)==0600U;}
vr_model_fs_result vr_model_fs_spool_create(vr_model_fs_owner *o){
    if(!upload_spool_authority())return VR_MODEL_FS_HELD;
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!o->probed||o->prior_exists||o->stage.fd>=0||o->spool_leaf[0]||o->spool_read>=0||o->spool_write>=0)
        return VR_MODEL_FS_HELD;
    char leaf_name[256];if(!random_leaf(".vr-model-upload-",leaf_name))return VR_MODEL_FS_NO_EFFECT;
    o->spool_write=guarded(o->root,leaf_name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(o->spool_write<0)return errno==EEXIST?VR_MODEL_FS_NO_EFFECT:unknown(o);
    memcpy(o->spool_leaf,leaf_name,strlen(leaf_name)+1U);
    if(fstat(o->spool_write,&o->spool_st)||!spool_mode(&o->spool_st)||o->spool_st.st_size||
       !named(o->root,o->spool_leaf,o->spool_write,&o->spool_st,o->mount)||fsync(o->root))return unknown(o);
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_spool_write(vr_model_fs_owner *o,const unsigned char *b,size_t n){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!b||!n||n>IO_CAP||o->spool_write<0||o->spool_sealed||(uint64_t)n>SPOOL_MAX-o->spool_bytes)
        return VR_MODEL_FS_HELD;
    size_t at=0;
    while(at<n){
        if(!owner_check(o,false)||!named(o->root,o->spool_leaf,o->spool_write,&o->spool_st,o->mount))return unknown(o);
        ssize_t got=write(o->spool_write,b+at,n-at);
        if(got<0&&errno==EINTR)continue;
        if(got<=0)return unknown(o);
        at+=(size_t)got;o->spool_bytes+=(uint64_t)got;
    }
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_spool_seal(vr_model_fs_owner *o,uint64_t expected){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(o->spool_sealed||o->spool_write<0||o->spool_read>=0||expected!=o->spool_bytes||expected>SPOOL_MAX)
        return VR_MODEL_FS_HELD;
    struct stat st;
    if(!named(o->root,o->spool_leaf,o->spool_write,&o->spool_st,o->mount)||fsync(o->spool_write)||
       fsync(o->root)||fstat(o->spool_write,&st)||!spool_mode(&st)||st.st_size<0||(uint64_t)st.st_size!=expected)
        return unknown(o);
    o->spool_st=st;
    if(!close_once(&o->spool_write))return unknown(o);
    /* Open pinned exact spool read-only only after write description closed.
     * Cooperative owner must exclude all other writers/descriptions. */
    o->spool_read=guarded(o->root,o->spool_leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0);
    if(o->spool_read<0||fstat(o->spool_read,&st)||!spool_stamp(&st,&o->spool_st)||
       !named(o->root,o->spool_leaf,o->spool_read,&o->spool_st,o->mount))return unknown(o);
    o->spool_sealed=true;return VR_MODEL_FS_OK;
}
bool vr_model_fs_spool_verify(vr_model_fs_owner *o,int fd){
    if(!owner_check(o,true)||!o->spool_sealed||o->spool_read<0||o->spool_write>=0)return false;
    struct stat s;int f=fcntl(fd,F_GETFL);
    bool ok=f>=0&&(f&O_ACCMODE)==O_RDONLY&&!(f&O_PATH)&&!fstat(fd,&s)&&spool_stamp(&s,&o->spool_st)&&
        mount_id(fd,o->mount)&&named(o->root,o->spool_leaf,o->spool_read,&o->spool_st,o->mount);
    if(!ok)o->poisoned=true;
    return ok;
}
vr_model_fs_result vr_model_fs_spool_info_get(vr_model_fs_owner *o,vr_model_fs_spool_info *out){
    if(out)*out=(vr_model_fs_spool_info){.fd=-1};
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!out||!o->spool_sealed)return VR_MODEL_FS_HELD;
    if(!vr_model_fs_spool_verify(o,o->spool_read))return unknown(o);
    *out=(vr_model_fs_spool_info){.fd=o->spool_read,.dev=(uint64_t)o->spool_st.st_dev,
        .ino=(uint64_t)o->spool_st.st_ino,.mount=o->mount,.size=(uint64_t)o->spool_st.st_size,
        .mtime_sec=o->spool_st.st_mtim.tv_sec,.mtime_ns=o->spool_st.st_mtim.tv_nsec,
        .ctime_sec=o->spool_st.st_ctim.tv_sec,.ctime_ns=o->spool_st.st_ctim.tv_nsec};
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_spool_remove(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,true);if(g!=VR_MODEL_FS_OK)return g;
    if(!o->spool_leaf[0]&&o->spool_read<0&&o->spool_write<0)return VR_MODEL_FS_OK;
    int fd=o->spool_sealed?o->spool_read:o->spool_write;
    if(fd<0||(o->spool_sealed&&!vr_model_fs_spool_verify(o,fd))||
       !named(o->root,o->spool_leaf,fd,&o->spool_st,o->mount)||
       unlinkat(o->root,o->spool_leaf,0)||fsync(o->root)||
       !close_once(&o->spool_read)||!close_once(&o->spool_write))return unknown(o);
    o->spool_leaf[0]=0;o->spool_sealed=false;o->spool_bytes=0;return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_root_dup(vr_model_fs_owner *o,int *out){
    if(!out||*out!=-1)return VR_MODEL_FS_HELD;
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    int fd=guarded(o->parent,o->root_leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
    if(fd<0)return VR_MODEL_FS_NO_EFFECT;
    *out=fd;
    return named(o->parent,o->root_leaf,fd,&o->root_st,o->mount)&&owner_check(o,false)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_verify_root_fd(vr_model_fs_owner *o,int fd){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    int flags=fcntl(fd,F_GETFL);
    return flags>=0&&!(flags&O_PATH)&&(flags&O_ACCMODE)==O_RDONLY&&
        named(o->parent,o->root_leaf,fd,&o->root_st,o->mount)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_root_path_matches(vr_model_fs_owner *o,const char *path,bool cleanup){
    vr_model_fs_result g=pre(o,cleanup);if(g!=VR_MODEL_FS_OK)return g;
    if(!path||path[0]!='/'||!path[1])return VR_MODEL_FS_HELD;
    size_t n=strnlen(path,4097U);if(n>4096U||path[n-1U]=='/')return VR_MODEL_FS_HELD;
    char rel[4097];memcpy(rel,path+1,n);size_t at=0; /* includes terminal NUL */
    for(size_t i=0;i<n;++i){
        if(rel[i]&&rel[i]!='/')continue;
        char save=rel[i];rel[i]=0;
        bool ok=leaf(rel+at,255U)&&(!save?!strcmp(rel+at,o->root_leaf):true);
        rel[i]=save;if(!ok)return VR_MODEL_FS_HELD;at=i+1U;
    }
#ifdef SYS_openat2
    int slash=open("/",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(slash<0)return unknown(o);
    struct open_how h={.flags=O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    int fd=(int)syscall(SYS_openat2,slash,rel,&h,sizeof(h));bool slash_ok=close(slash)==0;
    if(fd<0)return unknown(o);
    struct stat st;bool ok=slash_ok&&!fstat(fd,&st)&&identity(&st,&o->root_st)&&mount_id(fd,o->mount);
    if(close(fd))ok=false;
    return ok&&owner_check(o,cleanup)?VR_MODEL_FS_OK:unknown(o);
#else
    return VR_MODEL_FS_HELD;
#endif
}
vr_model_fs_result vr_model_fs_probe(vr_model_fs_owner *o,bool *prior){
    if(prior)*prior=false;
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!prior||o->probed||o->stage.fd>=0)return VR_MODEL_FS_HELD;
    if(!absent(o->root,o->name)){
        if(!init_named_token(o,&o->prior,o->name))return unknown(o);
        o->prior_exists=true;
    }
    o->probed=true;*prior=o->prior_exists;return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_stage(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!o->probed||o->stage.fd>=0||o->promoted)return VR_MODEL_FS_HELD;
    char name[256];if(!random_leaf(".vr-model-stage-",name))return VR_MODEL_FS_NO_EFFECT;
    if(!journal_begin(o,1U)||
       (o->prior_exists?!token_ok(o,&o->prior):!absent(o->root,o->name)))return unknown(o);
    if(o->prior_exists)o->journal_original=o->prior.st;
    memcpy(o->journal_stage,name,strlen(name)+1U);
    if(!absent(o->root,name)||!journal_write(o,"stage-intent",false))return unknown(o);
    if(mkdirat(o->root,name,0700))return unknown(o);
    memcpy(o->stage.leaf,name,strlen(name)+1U); /* retain even if open fails */
    if(!init_named_token(o,&o->stage,name)||fsync(o->root))return unknown(o);
    o->journal_new=o->stage.st;
    return journal_write(o,"staged",false)?VR_MODEL_FS_OK:unknown(o);
}
static bool normalize(const char *path,size_t n,char out[PATH_CAP+1U]){
    if(!path||!n||n>PATH_CAP||memchr(path,0,n)||path[0]=='/'||path[n-1U]=='/')return false;
    memcpy(out,path,n);out[n]=0;size_t at=0,depth=0;
    for(size_t i=0;i<=n;++i){
        if(i<n&&out[i]!='/')continue;
        char save=out[i];out[i]=0;
        bool ok=++depth<=DEPTH_CAP&&leaf(out+at,255U);out[i]=save;
        if(!ok)return false;at=i+1U;
    }
    return true;
}
/* Owned stage directory descriptor; no mount crossing or symlink. */
static int ensure_dir(vr_model_fs_owner *o,int parent,const char *name){
    if(!owner_check(o,false)||!token_ok(o,&o->stage)){errno=EPERM;return -1;}
    int fd=guarded(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
    if(fd<0&&errno==ENOENT){
        if(mkdirat(parent,name,0700))return -1;
        fd=guarded(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
        if(fd<0)return -1;
        if(fsync(parent)){close(fd);return -1;}
    }
    if(fd<0)return -1;
    struct stat st;
    if(fstat(fd,&st)||!dir_ok(&st)||!named(parent,name,fd,&st,o->mount)){close(fd);return -1;}
    return fd;
}
static int path_parent(vr_model_fs_owner *o,char rel[PATH_CAP+1U],char **last){
    int fd=fcntl(o->stage.fd,F_DUPFD_CLOEXEC,0);if(fd<0)return -1;
    char *p=rel,*s;
    while((s=strchr(p,'/'))){
        *s=0;int next=ensure_dir(o,fd,p);
        close(fd);if(next<0)return -1;fd=next;p=s+1;
    }
    *last=p;return fd;
}
vr_model_fs_result vr_model_fs_directory(vr_model_fs_owner *o,const char *path,size_t len){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    char rel[PATH_CAP+1U],*last=NULL;
    if(o->file>=0||!normalize(path,len,rel))return VR_MODEL_FS_HELD;
    if(!token_ok(o,&o->stage))return unknown(o);
    int parent=path_parent(o,rel,&last);if(parent<0)return unknown(o);
    int fd=ensure_dir(o,parent,last);close(parent);if(fd<0)return unknown(o);
    bool ok=fsync(fd)==0;
    if(close(fd))ok=false;
    return ok?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_file(vr_model_fs_owner *o,const char *path,size_t len,bool overwrite){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    char rel[PATH_CAP+1U],*last=NULL;
    if(o->file>=0||!normalize(path,len,rel))return VR_MODEL_FS_HELD;
    if(!token_ok(o,&o->stage))return unknown(o);
    int parent=path_parent(o,rel,&last);if(parent<0)return unknown(o);
    o->file_parent=parent;memcpy(o->file_leaf,last,strlen(last)+1U);
    if(!owner_check(o,false)||!token_ok(o,&o->stage))return unknown(o);
    o->file=guarded(parent,last,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(o->file<0&&errno==EEXIST&&overwrite){
        /* Never open a named existing special file for write before
         * proving the exact regular single-link staged inode. */
        int pin=guarded(parent,last,O_PATH|O_NOFOLLOW|O_CLOEXEC,0);
        if(pin<0||fstat(pin,&o->file_st)||!reg_ok(&o->file_st)||
           !named(parent,last,pin,&o->file_st,o->mount)){
            if(pin>=0)close(pin);return unknown(o);
        }
        o->file=guarded(parent,last,O_WRONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC,0);
        bool ok=o->file>=0&&named(parent,last,o->file,&o->file_st,o->mount);
        close(pin);if(!ok)return unknown(o);
    }else if(o->file<0||fstat(o->file,&o->file_st))return unknown(o);
    if(!reg_ok(&o->file_st)||!named(parent,last,o->file,&o->file_st,o->mount)||
       ftruncate(o->file,0))return unknown(o);
    o->written=0;return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_write(vr_model_fs_owner *o,const unsigned char *b,size_t len){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!b||!len||len>IO_CAP||o->file<0||(uint64_t)len>SIZE_CAP-o->written)return VR_MODEL_FS_HELD;
    if(!token_ok(o,&o->stage)||!named(o->file_parent,o->file_leaf,o->file,&o->file_st,o->mount))return unknown(o);
    size_t at=0;
    while(at<len){
        if(!owner_check(o,false))return unknown(o);
        ssize_t n=write(o->file,b+at,len-at);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)return unknown(o);
        at+=(size_t)n;o->written+=(uint64_t)n;
    }
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_sync_close(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(o->file<0)return VR_MODEL_FS_HELD;
    struct stat st;
    if(!token_ok(o,&o->stage)||!named(o->file_parent,o->file_leaf,o->file,&o->file_st,o->mount)||
       fstat(o->file,&st)||!reg_ok(&st)||st.st_size<0||(uint64_t)st.st_size!=o->written||
       fsync(o->file)||fsync(o->file_parent))return unknown(o);
    if(!close_once(&o->file)||!close_once(&o->file_parent))return unknown(o);
    o->written=0;return VR_MODEL_FS_OK;
}
static int no_replace(int root,const char *from,const char *to){
#ifdef SYS_renameat2
    return (int)syscall(SYS_renameat2,root,from,root,to,RENAME_NOREPLACE);
#else
    (void)root;(void)from;(void)to;errno=ENOSYS;return -1;
#endif
}
static bool move(vr_model_fs_owner *o,token *from,token *to,const char *name){
    if(!token_ok(o,from)||to->fd>=0||!absent(o->root,name))return false;
    if(no_replace(o->root,from->leaf,name))return false;
    *to=*from;init_token(from);memcpy(to->leaf,name,strlen(name)+1U);
    return token_ok(o,to)&&!fsync(o->root);
}
static bool run_walk(vr_model_fs_owner *,token *,bool remove,bool cleanup,uint64_t *);
vr_model_fs_result vr_model_fs_backup(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!o->prior_exists||o->file>=0||o->backup.fd>=0||o->promoted||o->stage.fd<0)return VR_MODEL_FS_HELD;
    if(!run_walk(o,&o->stage,false,false,NULL))return unknown(o);
    char name[256];if(!random_leaf(".vr-model-old-",name))return VR_MODEL_FS_NO_EFFECT;
    memcpy(o->journal_backup,name,strlen(name)+1U);
    if(o->journal_kind!=1U||!o->journal_active||!absent(o->root,name)||
       !journal_write(o,"backup-intent",false)||!move(o,&o->prior,&o->backup,name))return unknown(o);
    return journal_write(o,"backed-up",false)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_promote(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(o->promoted||o->file>=0||o->stage.fd<0||(o->prior_exists&&o->backup.fd<0))return VR_MODEL_FS_HELD;
    if(!run_walk(o,&o->stage,false,false,NULL)||fsync(o->stage.fd))return unknown(o);
    if(o->journal_kind!=1U||!o->journal_active||!journal_write(o,"promote-intent",false)||
       !move(o,&o->stage,&o->installed,o->name))return unknown(o);
    o->promoted=true;
    return journal_write(o,"promoted",false)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_restore(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,true);if(g!=VR_MODEL_FS_OK)return g;
    if(o->promoted||o->installed.fd>=0||o->backup.fd<0)return VR_MODEL_FS_HELD;
    if(o->journal_kind!=1U||!o->journal_active||!journal_write(o,"restore-intent",true)||
       !move(o,&o->backup,&o->prior,o->name))return unknown(o);
    return journal_write(o,"restored",true)?VR_MODEL_FS_OK:unknown(o);
}
/* All recursive operations on exact owned stage/backup/installed token.
 * Preflight full walk before any deletion; bounded second walk and exact
 * child descriptor revalidation before unlink. Cooperative owner domain
 * excludes all other writers; no claim of adversarial same-UID isolation. */
typedef struct {size_t count;uint64_t size;int64_t end;bool remove,cleanup;token *root;} walk;
static bool walk_tree(vr_model_fs_owner *o,int parent,unsigned depth,walk *w){
    if(depth>DEPTH_CAP||!owner_check(o,w->cleanup)||!token_ok(o,w->root)||now_ms()<0||now_ms()>=w->end)return false;
    int scan=guarded(parent,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
    if(scan<0)return false;
    DIR *d=fdopendir(scan);if(!d){close(scan);return false;}
    bool ok=true;
    for(;;){
        if(!owner_check(o,w->cleanup)||!token_ok(o,w->root)||now_ms()<0||now_ms()>=w->end){ok=false;break;}
        errno=0;struct dirent *row=readdir(d);
        if(!row){if(errno)ok=false;break;}
        if(!strcmp(row->d_name,".")||!strcmp(row->d_name,".."))continue;
        if(++w->count>WALK_CAP||!leaf(row->d_name,255U)){ok=false;break;}
        int fd=guarded(parent,row->d_name,O_PATH|O_NOFOLLOW|O_CLOEXEC,0);
        struct stat st;
        if(fd<0||fstat(fd,&st)||!named(parent,row->d_name,fd,&st,o->mount)){
            if(fd>=0)close(fd);ok=false;break;
        }
        bool is_dir=dir_ok(&st);
        if(is_dir){
            int child=guarded(parent,row->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,0);
            if(child<0||!named(parent,row->d_name,child,&st,o->mount)||!walk_tree(o,child,depth+1U,w))ok=false;
            if(child>=0)close(child);
        }else if(reg_ok(&st)&&st.st_size>=0&&(uint64_t)st.st_size<=SIZE_CAP-w->size)w->size+=(uint64_t)st.st_size;
        else ok=false;
        if(ok&&w->remove){
            if(!owner_check(o,true)||!token_ok(o,w->root)||
               !named(parent,row->d_name,fd,&st,o->mount)||unlinkat(parent,row->d_name,is_dir?AT_REMOVEDIR:0))ok=false;
        }
        close(fd);if(!ok)break;
    }
    if(closedir(d))ok=false;
    if(ok&&w->remove&&fsync(parent))ok=false;
    return ok;
}
static bool run_walk(vr_model_fs_owner *o,token *t,bool remove,bool cleanup,uint64_t *size){
    int64_t now=now_ms();if(now<0||!token_ok(o,t))return false;
    walk w={.end=now+30000,.remove=remove,.cleanup=cleanup,.root=t};
    if(!cleanup&&o->deadline<w.end)w.end=o->deadline;
    if(!walk_tree(o,t->fd,0,&w)||!token_ok(o,t))return false;
    if(size)*size=w.size;
    return true;
}
vr_model_fs_result vr_model_fs_inspect(vr_model_fs_owner *o,uint64_t *size){
    if(size)*size=0;
    vr_model_fs_result g=pre(o,false);if(g!=VR_MODEL_FS_OK)return g;
    if(!size||!o->promoted)return VR_MODEL_FS_HELD;
    if(!run_walk(o,&o->installed,false,false,size)){*size=0;return unknown(o);}
    return VR_MODEL_FS_OK;
}
static vr_model_fs_result remove_token(vr_model_fs_owner *o,token *t){
    vr_model_fs_result g=pre(o,true);if(g!=VR_MODEL_FS_OK)return g;
    if(o->file>=0||t->fd<0)return VR_MODEL_FS_HELD;
    const bool stage=t==&o->stage;
    if(o->journal_kind!=1U||!o->journal_active||!run_walk(o,t,false,true,NULL)||
       !journal_write(o,stage?"stage-remove-intent":"backup-remove-intent",true)||
       !run_walk(o,t,true,true,NULL)||!token_ok(o,t)||
       unlinkat(o->root,t->leaf,AT_REMOVEDIR)||fsync(o->root)||!close_once(&t->fd))return unknown(o);
    init_token(t);
    return journal_write(o,stage?"stage-removed":"backup-removed",true)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_remove_stage(vr_model_fs_owner *o){return o?remove_token(o,&o->stage):VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_remove_backup(vr_model_fs_owner *o){
    if(!o||!o->promoted)return VR_MODEL_FS_HELD;
    return remove_token(o,&o->backup);
}
vr_model_fs_result vr_model_fs_abort_file(vr_model_fs_owner *o){
    vr_model_fs_result g=pre(o,true);if(g!=VR_MODEL_FS_OK)return g;
    if(o->file>=0&&(!token_ok(o,&o->stage)||!named(o->file_parent,o->file_leaf,o->file,&o->file_st,o->mount)))return unknown(o);
    if(!close_once(&o->file)||!close_once(&o->file_parent))return unknown(o);
    o->written=0;return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_release(vr_model_fs_owner **owned){
    if(!owned||!*owned)return VR_MODEL_FS_HELD;
    vr_model_fs_owner *o=*owned;
    vr_model_fs_result g=pre(o,true);if(g!=VR_MODEL_FS_OK)return g;
    if(o->file>=0||o->file_parent>=0||o->stage.fd>=0||o->backup.fd>=0||
       o->stage.leaf[0]||o->backup.leaf[0]||o->spool_leaf[0]||o->spool_read>=0||o->spool_write>=0)return VR_MODEL_FS_HELD;
    if((o->prior.fd>=0&&!token_ok(o,&o->prior))||
       (o->installed.fd>=0&&!token_ok(o,&o->installed)))return unknown(o);
    if(!close_once(&o->prior.fd)||!close_once(&o->installed.fd))return unknown(o);
    if(!journal_finish(o))return unknown(o);
    if(!close_once(&o->root)||!close_once(&o->parent))return unknown(o);
    /* Last close releases exact flock; on Linux close failure never
     * retry stale descriptor, report poison/uncertainty to owner domain. */
    if(!close_once(&o->lock))return unknown(o);
    free(o);*owned=NULL;return VR_MODEL_FS_OK;
}
/* No mutation entrypoint accepts this opaque reader. It uses the same
 * independent OFD acquisition and pinned identities as the writer. */
struct vr_model_fs_reader {
    vr_model_fs_owner *owned;
    char root[PATH_CAP+1U],path[PATH_CAP+1U];
    /* Failed close evidence only, never a live descriptor to retry on Linux. */
    int uncertain_dup_fd,uncertain_dup_errno;
};
vr_model_fs_result vr_model_fs_reader_verify(vr_model_fs_reader *r,const char *path){
    if(!r||!r->owned||!path||strnlen(path,PATH_CAP+1U)>PATH_CAP||strcmp(r->path,path))
        return VR_MODEL_FS_HELD;
    vr_model_fs_owner *o=r->owned;
    vr_model_fs_result g=vr_model_fs_root_path_matches(o,r->root,true);
    if(g!=VR_MODEL_FS_OK)return g;
    return token_ok(o,&o->prior)&&owner_check(o,true)?VR_MODEL_FS_OK:unknown(o);
}
vr_model_fs_result vr_model_fs_reader_acquire(const vr_model_fs_root_proof *p,
    const char *root,const char *name,bool qualified,int64_t deadline,
    const atomic_bool *cancel,vr_model_fs_reader **out){
    if(!out||*out||!qualified||!root||root[0]!='/'||!model_name(name))
        return VR_MODEL_FS_HELD;
    size_t a=strnlen(root,PATH_CAP+1U),b=strlen(name);
    if(a<2U||a>PATH_CAP||root[a-1U]=='/'||b+1U>PATH_CAP-a)
        return VR_MODEL_FS_HELD;
    vr_model_fs_reader *r=calloc(1,sizeof(*r));if(!r)return VR_MODEL_FS_NO_EFFECT;
    memcpy(r->root,root,a+1U);memcpy(r->path,root,a);
    r->path[a]='/';memcpy(r->path+a+1U,name,b+1U);
    vr_model_fs_result g=acquire_lock(p,name,qualified,true,deadline,cancel,&r->owned);
    if(!r->owned){free(r);return g;}
    /* Even a failed acquired proof retains the exact lock; never keep a
     * request-owned cancellation pointer beyond acquisition. */
    vr_model_fs_owner *o=r->owned;
    if(g==VR_MODEL_FS_OK){
        g=vr_model_fs_root_path_matches(o,r->root,false);
        if(g==VR_MODEL_FS_OK&&init_named_token(o,&o->prior,name)&&
           run_walk(o,&o->prior,false,false,NULL)&&owner_check(o,false))
            g=VR_MODEL_FS_OK;
        else if(g==VR_MODEL_FS_OK)g=unknown(o);
    }
    o->cancel=NULL;
    if(g!=VR_MODEL_FS_OK){vr_model_fs_retain_uncertain(o);*out=r;return VR_MODEL_FS_UNCERTAIN;}
    *out=r;
    g=vr_model_fs_reader_verify(r,r->path);
    if(g!=VR_MODEL_FS_OK){vr_model_fs_retain_uncertain(o);return VR_MODEL_FS_UNCERTAIN;}
    return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_reader_child_lock_dup(vr_model_fs_reader *r,
    const char *path,int *out){
    if(!out||*out!=-1)return VR_MODEL_FS_HELD;
    vr_model_fs_result g=vr_model_fs_reader_verify(r,path);
    if(g!=VR_MODEL_FS_OK)return g;
    vr_model_fs_owner *o=r->owned;
    int fd=fcntl(o->lock,F_DUPFD_CLOEXEC,5);if(fd<0)return VR_MODEL_FS_NO_EFFECT;
    if(!named(o->root,LOCK_LEAF,fd,&o->lock_st,o->mount)||
       vr_model_fs_reader_verify(r,path)!=VR_MODEL_FS_OK){
        /* Parent original description still holds the lock; do not
         * overwrite the caller's descriptor destination on failure. */
        if(close(fd)!=0){r->uncertain_dup_fd=fd;r->uncertain_dup_errno=errno;}
        return unknown(o);
    }
    *out=fd;return VR_MODEL_FS_OK;
}
void vr_model_fs_reader_retain_uncertain(vr_model_fs_reader *r){
    if(r)vr_model_fs_retain_uncertain(r->owned);
}
vr_model_fs_result vr_model_fs_reader_release(vr_model_fs_reader **owned){
    if(!owned||!*owned)return VR_MODEL_FS_HELD;
    vr_model_fs_reader *r=*owned;
    vr_model_fs_result g=vr_model_fs_reader_verify(r,r->path);
    if(g!=VR_MODEL_FS_OK)return g;
    g=vr_model_fs_release(&r->owned);
    if(g==VR_MODEL_FS_OK){free(r);*owned=NULL;}
    return g;
}
#else
/* Normal build never calls a syscall or uses an operator credential. */
vr_model_fs_result vr_model_fs_acquire(const vr_model_fs_root_proof *p,const char *name,bool owner,
    int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **o){
    (void)p;(void)name;(void)owner;(void)deadline;(void)cancel;(void)o;return VR_MODEL_FS_HELD;
}
#define STUB1(n) vr_model_fs_result n(vr_model_fs_owner *o){(void)o;return VR_MODEL_FS_HELD;}
void vr_model_fs_retain_uncertain(vr_model_fs_owner *o){(void)o;}
STUB1(vr_model_fs_verify)
STUB1(vr_model_fs_spool_create)
STUB1(vr_model_fs_spool_remove)
vr_model_fs_result vr_model_fs_spool_write(vr_model_fs_owner *o,const unsigned char *b,size_t n){(void)o;(void)b;(void)n;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_spool_seal(vr_model_fs_owner *o,uint64_t n){(void)o;(void)n;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_spool_info_get(vr_model_fs_owner *o,vr_model_fs_spool_info *p){(void)o;if(p)*p=(vr_model_fs_spool_info){.fd=-1};return VR_MODEL_FS_HELD;}
bool vr_model_fs_spool_verify(vr_model_fs_owner *o,int fd){(void)o;(void)fd;return false;}
vr_model_fs_result vr_model_fs_destination_probe(vr_model_fs_owner *o,bool *p){(void)o;if(p)*p=false;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_root_dup(vr_model_fs_owner *o,int *fd){(void)o;(void)fd;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_verify_root_fd(vr_model_fs_owner *o,int fd){(void)o;(void)fd;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_root_path_matches(vr_model_fs_owner *o,const char *p,bool c){(void)o;(void)p;(void)c;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_delete_journal(vr_model_fs_owner *o,vr_model_delete_journal_phase p,
    const char *q,int f,int d,const unsigned char h[32]){(void)o;(void)p;(void)q;(void)f;(void)d;(void)h;return VR_MODEL_FS_HELD;}
STUB1(vr_model_fs_stage)
STUB1(vr_model_fs_sync_close)
STUB1(vr_model_fs_backup)
STUB1(vr_model_fs_promote)
STUB1(vr_model_fs_restore)
STUB1(vr_model_fs_remove_stage)
STUB1(vr_model_fs_remove_backup)
STUB1(vr_model_fs_abort_file)
vr_model_fs_result vr_model_fs_probe(vr_model_fs_owner *o,bool *p){(void)o;if(p)*p=false;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_directory(vr_model_fs_owner *o,const char *p,size_t n){(void)o;(void)p;(void)n;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_file(vr_model_fs_owner *o,const char *p,size_t n,bool w){(void)o;(void)p;(void)n;(void)w;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_write(vr_model_fs_owner *o,const unsigned char *b,size_t n){(void)o;(void)b;(void)n;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_inspect(vr_model_fs_owner *o,uint64_t *s){(void)o;if(s)*s=0;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_release(vr_model_fs_owner **o){(void)o;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_reader_acquire(const vr_model_fs_root_proof *p,const char *r,const char *n,
    bool q,int64_t d,const atomic_bool *c,vr_model_fs_reader **o){
    (void)p;(void)r;(void)n;(void)q;(void)d;(void)c;(void)o;return VR_MODEL_FS_HELD;
}
vr_model_fs_result vr_model_fs_reader_verify(vr_model_fs_reader *r,const char *p){
    (void)r;(void)p;return VR_MODEL_FS_HELD;
}
vr_model_fs_result vr_model_fs_reader_child_lock_dup(vr_model_fs_reader *r,const char *p,int *fd){
    (void)r;(void)p;(void)fd;return VR_MODEL_FS_HELD;
}
void vr_model_fs_reader_retain_uncertain(vr_model_fs_reader *r){(void)r;}
vr_model_fs_result vr_model_fs_reader_release(vr_model_fs_reader **r){(void)r;return VR_MODEL_FS_HELD;}
#endif
