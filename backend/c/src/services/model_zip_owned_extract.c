#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_zip_owned_extract.h"
static bool zip_extract_authority(void){return false;}
#include <stdlib.h>
#include <string.h>
#if defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1
#include "videoroll/crypto.h"
#include <time.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#define WIRE_MAX UINT64_C(21474836480)
#define OUTPUT_MAX UINT64_C(42949672960)
#define MEMBER_MAX 100000U
#define NAME_MAX_BYTES 4096U
#define PATH_MEMORY_MAX (32U*1024U*1024U)
#define STREAM_CAP (256U*1024U)
typedef struct {
    char *path;
    size_t index;
    unsigned char raw_hash[32],decoded_hash[32];
    size_t raw_len,decoded_len;
    uint64_t local_offset,compressed_size,size;
    uint32_t crc,unix_mode;
    uint16_t method,flags;
    bool directory,has_unix_mode;
} member;
static bool active(int64_t deadline,const atomic_bool *cancel){
    struct timespec ts;if(clock_gettime(CLOCK_MONOTONIC,&ts))return false;
    int64_t now=(int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool ops_ok(const vr_zip_owned_extract_ops *o){
    return o&&o->verify&&o->archive_open&&o->metadata&&o->stage_create&&o->directory_create&&
        o->file_create&&o->member_open&&o->member_read&&o->file_write&&o->member_close&&
        o->file_sync_close&&o->archive_close&&o->install&&o->inspect_installed&&o->abort&&o->release;
}
static bool done(vr_zip_owned_op op,bool *uncertain){
    if(op==VR_ZIP_OWNED_DONE)return true;
    if(op!=VR_ZIP_OWNED_NO_EFFECT)*uncertain=true;
    return false;
}
static void error(vr_zip_owned_extract_result *r,unsigned status,const char *s){
    r->status=status;r->detail=s;
}
/* Original normalizes backslash -> slash then trims trailing separators
 * only on dirs, rejects leading slash, empty/dot/dotdot/NUL components.
 * Conservative extra control/length/depth holds; never rewrite a path. */
static bool path(const vr_zip_owned_metadata *m,char out[NAME_MAX_BYTES+1U]){
    if(!m->raw_name||!m->raw_len||m->raw_len>NAME_MAX_BYTES||memchr(m->raw_name,0,m->raw_len)||
       !m->decoded_name||!m->decoded_len||m->decoded_len>NAME_MAX_BYTES||
       memchr(m->decoded_name,0,m->decoded_len))return false;
    size_t n=m->decoded_len;
    for(int32_t at=0;at<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t*)m->decoded_name,at,(int32_t)n,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return false;
    }
    for(size_t i=0;i<n;++i)out[i]=m->decoded_name[i]=='\\'?'/':m->decoded_name[i];
    if(out[0]=='/'||m->directory!=(out[n-1U]=='/'))return false;
    if(m->directory)while(n&&out[n-1U]=='/')--n;
    if(!n)return false;
    out[n]=0;size_t start=0,components=0;
    for(size_t i=0;i<=n;++i){
        if(i<n&&out[i]!='/')continue;
        size_t len=i-start;
        if(!len||len>255U||++components>50U||(len==1U&&out[start]=='.')||
           (len==2U&&!memcmp(out+start,"..",2U)))return false;
        start=i+1U;
    }
    return true;
}
static bool supported(const vr_zip_owned_metadata *m,uint64_t wire){
    if(!m->metadata_verified||m->local_offset>=wire||m->compressed_size>wire-m->local_offset||
       (m->flags&UINT16_C(0x2041)))return false; /* encrypted/strong/masked */
    if(m->method!=0U&&m->method!=8U&&m->method!=12U&&m->method!=14U)return false;
    if(m->has_unix_mode){
        uint32_t kind=m->unix_mode&0170000U;
        if(kind&&kind!=0100000U&&kind!=0040000U)return false; /* symlink + special */
        if((kind==0040000U&&!m->directory)||(kind==0100000U&&m->directory))return false;
    }
    if(m->directory&&(m->size||m->crc))return false;
    return true;
}
static bool fingerprint(const vr_zip_owned_metadata *m,member *e){
    if(!vr_crypto_sha256(m->raw_name,m->raw_len,e->raw_hash)||
       !vr_crypto_sha256((const unsigned char*)m->decoded_name,m->decoded_len,e->decoded_hash))return false;
    e->raw_len=m->raw_len;e->decoded_len=m->decoded_len;
    e->local_offset=m->local_offset;e->compressed_size=m->compressed_size;e->size=m->size;
    e->crc=m->crc;e->unix_mode=m->unix_mode;e->method=m->method;e->flags=m->flags;
    e->directory=m->directory;e->has_unix_mode=m->has_unix_mode;return true;
}
static bool same(const member *a,const member *b){
    return a->raw_len==b->raw_len&&a->decoded_len==b->decoded_len&&
        !memcmp(a->raw_hash,b->raw_hash,32U)&&!memcmp(a->decoded_hash,b->decoded_hash,32U)&&
        a->local_offset==b->local_offset&&a->compressed_size==b->compressed_size&&a->size==b->size&&
        a->crc==b->crc&&a->unix_mode==b->unix_mode&&a->method==b->method&&a->flags==b->flags&&
        a->directory==b->directory&&a->has_unix_mode==b->has_unix_mode;
}
static void crc_table(uint32_t table[256]){
    for(uint32_t i=0;i<256U;++i){uint32_t c=i;
        for(unsigned j=0;j<8U;++j)c=(c>>1U)^((c&1U)?UINT32_C(0xedb88320):0U);
        table[i]=c;
    }
}
static uint32_t crc_update(const uint32_t table[256],uint32_t crc,const unsigned char *data,size_t n){
    for(size_t i=0;i<n;++i)crc=table[(crc^data[i])&255U]^(crc>>8U);
    return crc;
}
static int order(const void *a,const void *b){
    const member *x=*(const member *const*)a,*y=*(const member *const*)b;
    int cmp=strcmp(x->path,y->path);
    return cmp?cmp:x->index<y->index?-1:x->index>y->index?1:0;
}
static bool logical_size(member **sorted,size_t n,uint64_t *size){
    *size=0;qsort(sorted,n,sizeof(*sorted),order);
    for(size_t i=0;i<n;++i){
        if(i+1U<n&&!strcmp(sorted[i]->path,sorted[i+1U]->path))continue;
        if(!sorted[i]->directory){
            if(sorted[i]->size>OUTPUT_MAX-*size)return false;
            *size+=sorted[i]->size;
        }
    }
    return true;
}
#endif
bool vr_zip_owned_extract(bool owner,bool writer_lock,void **owned,uint64_t wire,
    const vr_zip_owned_extract_ops *ops,int64_t deadline,const atomic_bool *cancel,
    vr_zip_owned_extract_result *r){
    if(!r||r->ownership_uncertain||r->installed)return false;
    *r=(vr_zip_owned_extract_result){.status=501,.detail="ZIP owner not qualified"};
    if(!zip_extract_authority())return false;
#if !defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) || VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT != 1
    (void)owner;(void)writer_lock;(void)owned;(void)wire;(void)ops;(void)deadline;(void)cancel;return false;
#else
    if(!owner||!writer_lock||!owned||!*owned||!ops_ok(ops)||!active(deadline,cancel))return false;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))return false;
    void *ctx=ops->context,*tx=*owned;
    bool uncertain=false,prior=false,stage=false,handles=false;
    size_t count=0,path_bytes=0;member *entries=NULL,**sorted=NULL;
    unsigned char *buf=NULL;uint64_t declared=0,actual=0,logical=0,inspected=0;
    char rel[NAME_MAX_BYTES+1U];uint32_t table[256];crc_table(table);
    error(r,500,"ZIP extraction incomplete");
    /* No destructive cleanup/release before exact ownership proof, even
     * if the supplied wire length is already invalid. */
    if(!done(ops->verify(ctx,tx,wire,&prior),&uncertain)){uncertain=true;goto finish;}
    if(wire>WIRE_MAX){error(r,413,"model zip too large");goto finish;}
    if(!wire){error(r,400,"invalid ZIP archive");goto finish;}
    if(prior){error(r,400,"model already exists; delete it first");goto finish;}
    if(!active(deadline,cancel))goto stopped;
    if(!done(ops->archive_open(ctx,tx,&count),&uncertain)){error(r,400,"invalid ZIP archive");goto finish;}
    handles=true;
    if(count>MEMBER_MAX){error(r,413,"zip contains too many entries");goto finish;}
    entries=calloc(count?count:1U,sizeof(*entries));sorted=calloc(count?count:1U,sizeof(*sorted));
    if(!entries||!sorted)goto finish;
    /* First pass: every exact member and aggregate declared size before
     * any extraction stage exists. Preserve original archive order. */
    for(size_t i=0;i<count;++i){
        if(!active(deadline,cancel))goto stopped;
        vr_zip_owned_metadata m={0};
        if(!done(ops->metadata(ctx,tx,i,&m),&uncertain)||
           !supported(&m,wire)||!path(&m,rel)||!fingerprint(&m,&entries[i])){
            error(r,400,"invalid ZIP entry");goto finish;
        }
        size_t n=strlen(rel)+1U;
        if(n>PATH_MEMORY_MAX-path_bytes){error(r,503,"ZIP path ledger exceeds qualified memory bound");goto finish;}
        entries[i].path=malloc(n);if(!entries[i].path)goto finish;
        memcpy(entries[i].path,rel,n);path_bytes+=n;entries[i].index=i;sorted[i]=&entries[i];
        if(!m.directory){
            if(m.size>OUTPUT_MAX-declared){error(r,413,"zip uncompressed size too large");goto finish;}
            declared+=m.size;
        }
    }
    if(!logical_size(sorted,count,&logical))goto finish;
    if(!active(deadline,cancel))goto stopped;
    if(!done(ops->stage_create(ctx,tx),&uncertain))goto finish;
    stage=true;buf=malloc(STREAM_CAP);if(!buf)goto finish;
    /* Second pass: exact immutable central/local metadata + normalized
     * path fingerprint rechecked before each ordered directory/file action. */
    for(size_t i=0;i<count;++i){
        if(!active(deadline,cancel))goto stopped;
        vr_zip_owned_metadata m={0};member now={0};member *e=&entries[i];
        if(!done(ops->metadata(ctx,tx,i,&m),&uncertain)||
           !supported(&m,wire)||!path(&m,rel)||!fingerprint(&m,&now)||
           !same(e,&now)||strcmp(rel,e->path)){
            uncertain=true;error(r,503,"ZIP sealed metadata identity lost");goto finish;
        }
        if(m.directory){
            if(!done(ops->directory_create(ctx,tx,e->path),&uncertain))goto finish;
            continue;
        }
        if(!done(ops->file_create(ctx,tx,e->path),&uncertain))goto finish;
        if(!done(ops->member_open(ctx,tx,i),&uncertain)){error(r,400,"invalid ZIP entry");goto finish;}
        uint64_t copied=0;uint32_t crc=UINT32_MAX;
        for(;;){
            if(!active(deadline,cancel))goto stopped;
            size_t n=0;bool eof=false;
            if(!done(ops->member_read(ctx,tx,buf,STREAM_CAP,&n,&eof,deadline,cancel),&uncertain)){
                error(r,400,"invalid ZIP member");goto finish;
            }
            if(n>STREAM_CAP||(!n&&!eof)||(n&&eof)){uncertain=true;goto finish;}
            if(eof)break;
            if((uint64_t)n>OUTPUT_MAX-actual){error(r,413,"zip uncompressed size too large");goto finish;}
            if((uint64_t)n>e->size-copied){error(r,400,"invalid ZIP member length");goto finish;}
            crc=crc_update(table,crc,buf,n);
            if(!active(deadline,cancel))goto stopped;
            if(!done(ops->file_write(ctx,tx,buf,n),&uncertain))goto finish;
            copied+=(uint64_t)n;actual+=(uint64_t)n;
        }
        if(copied!=e->size||(crc^UINT32_MAX)!=e->crc){error(r,400,"invalid ZIP member checksum or length");goto finish;}
        if(!done(ops->member_close(ctx,tx),&uncertain)){error(r,400,"invalid ZIP member");goto finish;}
        if(!done(ops->file_sync_close(ctx,tx),&uncertain))goto finish;
    }
    if(actual!=declared){error(r,400,"invalid ZIP archive size");goto finish;}
    if(!active(deadline,cancel))goto stopped;
    if(!done(ops->archive_close(ctx,tx),&uncertain))goto finish;
    handles=false;
    if(!active(deadline,cancel))goto stopped;
    /* Never overwrite old model, even if unexpected concurrent creation. */
    if(!done(ops->install(ctx,tx),&uncertain))goto finish;
    r->installed=true;stage=false;
    if(!active(deadline,cancel))goto stopped;
    if(!done(ops->inspect_installed(ctx,tx,&inspected),&uncertain)||inspected!=logical){
        error(r,500,"installed model size inspection failed");goto finish;
    }
    if(!active(deadline,cancel))goto stopped;
    r->logical_bytes=logical;error(r,200,NULL);goto finish;
stopped:error(r,503,"ZIP extraction canceled or deadline expired");
finish:
    if(entries)for(size_t i=0;i<count;++i)free(entries[i].path);
    free(entries);free(sorted);free(buf);
    /* Abort only known owned handles/stage; do not touch installed model.
     * Even NO_EFFECT cleanup failure retains exact transaction and lock. */
    if(!uncertain&&(handles||stage)&&!ops->abort(ctx,tx,stage))uncertain=true;
    if(!uncertain){
        if(ops->release(ctx,tx))*owned=NULL;
        else uncertain=true;
    }
    if(uncertain){r->ownership_uncertain=true;r->logical_bytes=0;
        error(r,503,"ZIP ownership retained; operator recovery required");}
    return r->status==200&&!uncertain;
#endif
}
