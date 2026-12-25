#define _GNU_SOURCE
#include "videoroll/model_zip_decoder.h"
static bool zip_decoder_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1
#include "videoroll/crypto.h"
#include <zip.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>
#define ZIP_WIRE_MAX UINT64_C(21474836480)
#define ZIP_CD_MAX (64U*1024U*1024U)
#define ZIP_COUNT_MAX 100000U
#define ZIP_NAME_MAX 4096U
#define ZIP_EXTRA_MAX 4096U
#define ZIP_READ_MAX (256U*1024U)
#define ZIP_TAIL_MAX (65535U+22U)
#define EOCD_SIG UINT32_C(0x06054b50)
#define ZIP64_EOCD_SIG UINT32_C(0x06064b50)
#define ZIP64_LOC_SIG UINT32_C(0x07064b50)
#define CD_SIG UINT32_C(0x02014b50)
#define LOCAL_SIG UINT32_C(0x04034b50)
#define DESC_SIG UINT32_C(0x08074b50)
typedef struct {
    uint64_t central,local,data_end,extent_end,comp,size;
    uint32_t crc,attrs;
    uint16_t method,flags,name_len;
    uint8_t os;
    bool descriptor,descriptor64;
    unsigned char name_hash[32];
} record;
struct vr_zip_decoder {
    int pin;
    struct stat stamp;
    uint64_t mount,wire,cd,cd_end;
    int64_t deadline;
    const atomic_bool *cancel;
    void *owner;
    bool (*still_owned)(void *,int);
    zip_t *archive;zip_file_t *file;
    record *rows;size_t count,active_index;
    uint64_t member_bytes;
    bool poisoned,eof;
    unsigned char name[ZIP_NAME_MAX+1U];
};
static uint16_t u16(const unsigned char *p){return (uint16_t)((uint16_t)p[0]|((uint16_t)p[1]<<8U));}
static uint32_t u32(const unsigned char *p){return (uint32_t)u16(p)|((uint32_t)u16(p+2)<<16U);}
static uint64_t u64(const unsigned char *p){return (uint64_t)u32(p)|((uint64_t)u32(p+4)<<32U);}
static int64_t now_ms(void){struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;}
static bool active(vr_zip_decoder *d){
    int64_t n=now_ms();return d&&!d->poisoned&&n>=0&&n<d->deadline&&(!d->cancel||!atomic_load(d->cancel));
}
static bool mount_ok(int fd,uint64_t mount){
    struct statx s={0};return !statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&s)&&
        (s.stx_mask&STATX_MNT_ID)&&s.stx_mnt_id==mount;
}
static bool stamp_eq(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool verify(vr_zip_decoder *d){
    struct stat s;int f;
    if(!d||d->poisoned||!d->still_owned(d->owner,d->pin)||
       (f=fcntl(d->pin,F_GETFL))<0||(f&O_ACCMODE)!=O_RDONLY||(f&O_PATH)||
       fstat(d->pin,&s)||!stamp_eq(&s,&d->stamp)||!mount_ok(d->pin,d->mount)){
        if(d)d->poisoned=true;return false;
    }
    return true;
}
static bool span(uint64_t pos,uint64_t n,uint64_t end){return pos<=end&&n<=end-pos;}
static bool bytes(vr_zip_decoder *d,uint64_t pos,unsigned char *out,size_t n){
    if(!span(pos,n,d->wire)||!active(d)||!verify(d))return false;
    size_t at=0;
    while(at<n){
        if(!active(d)||!verify(d))return false;
        ssize_t got=pread(d->pin,out+at,n-at,(off_t)(pos+at));
        if(got<0&&errno==EINTR)continue;
        if(got<=0)return false;at+=(size_t)got;
    }
    return verify(d);
}
/* Exactly one EOF record whose comment reaches physical EOF. Support
 * single-disk ordinary or fixed 44-byte ZIP64 EOF record + locator.
 * No split, self-extracting prefix, gaps, alternate EOCD candidate. */
static bool directory(vr_zip_decoder *d,size_t *count,uint64_t *end){
    size_t n=d->wire<ZIP_TAIL_MAX?(size_t)d->wire:ZIP_TAIL_MAX;
    if(n<22U)return false;
    unsigned char *buf=malloc(n);if(!buf)return false;
    uint64_t base=d->wire-n;bool ok=false;size_t found=SIZE_MAX;
    if(!bytes(d,base,buf,n))goto done;
    for(size_t i=0;i+22U<=n;++i)
        if(u32(buf+i)==EOCD_SIG&&(size_t)u16(buf+i+20U)==n-i-22U){
            if(found!=SIZE_MAX)goto done;found=i;
        }
    if(found==SIZE_MAX)goto done;
    const unsigned char *e=buf+found;
    if(u16(e+4U)||u16(e+6U)||u16(e+8U)!=u16(e+10U))goto done;
    uint64_t entries=u16(e+10U),cd_size=u32(e+12U),cd_pos=u32(e+16U),eocd=base+found,cd_end=eocd;
    bool sentinel=entries==UINT16_MAX||cd_size==UINT32_MAX||cd_pos==UINT32_MAX;
    unsigned char loc[20];bool locator=false;
    if(eocd>=sizeof(loc)){
        if(!bytes(d,eocd-sizeof(loc),loc,sizeof(loc)))goto done;
        locator=u32(loc)==ZIP64_LOC_SIG;
    }
    if(sentinel||locator){
        unsigned char z[56];
        if(!locator||u32(loc+4U)||u32(loc+16U)!=1U)goto done;
        uint64_t zpos=u64(loc+8U);
        if(!span(zpos,sizeof(z),eocd-sizeof(loc))||zpos+sizeof(z)!=eocd-sizeof(loc)||
           !bytes(d,zpos,z,sizeof(z))||u32(z)!=ZIP64_EOCD_SIG||u64(z+4U)!=44U||
           u32(z+16U)||u32(z+20U)||u64(z+24U)!=u64(z+32U))goto done;
        uint64_t en=u64(z+32U),sz=u64(z+40U),off=u64(z+48U);
        if((entries!=UINT16_MAX&&entries!=en)||(cd_size!=UINT32_MAX&&cd_size!=sz)||
           (cd_pos!=UINT32_MAX&&cd_pos!=off))goto done;
        entries=en;cd_size=sz;cd_pos=off;cd_end=zpos;
    }
    if(entries>ZIP_COUNT_MAX||cd_size>ZIP_CD_MAX||!span(cd_pos,cd_size,cd_end)||
       cd_pos+cd_size!=cd_end||entries>cd_size/46U)goto done;
    d->cd=cd_pos;d->cd_end=cd_end;*count=(size_t)entries;*end=cd_end;ok=true;
done:free(buf);return ok;
}
/* ZIP64 extra sentinel fields in exact spec order. Other qualified
 * non-name metadata tags only; no Unicode path/comment override, AES,
 * alternate attributes or unclassified extra fields. */
typedef struct {uint64_t size,comp,local;bool size64,comp64,local64;} zfields;
static bool extras(const unsigned char *p,size_t n,zfields *f){
    size_t at=0;bool seen=false,need=f->size64||f->comp64||f->local64;
    while(at<n){
        if(n-at<4U)return false;
        uint16_t tag=u16(p+at),len=u16(p+at+2U);at+=4U;
        if((size_t)len>n-at)return false;
        if(tag==0x0001U){
            size_t expected=8U*((unsigned)f->size64+(unsigned)f->comp64+(unsigned)f->local64),i=0;
            if(seen||!need||len!=expected)return false;
            if(f->size64){f->size=u64(p+at+i);i+=8U;}
            if(f->comp64){f->comp=u64(p+at+i);i+=8U;}
            if(f->local64)f->local=u64(p+at+i);
            seen=true;
        }else if(tag!=0x5455U&&tag!=0x7875U&&tag!=0x000aU)return false;
        at+=len;
    }
    return seen==need;
}
static bool raw_name(const unsigned char *p,size_t n,uint16_t flags){
    if(!n||n>ZIP_NAME_MAX||memchr(p,0,n))return false;
    for(size_t i=0;i<n;++i)if(p[i]>=0x80U&&!(flags&0x0800U))return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT(p,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static bool parse_entry(vr_zip_decoder *d,uint64_t pos,uint64_t cd_end,record *r,uint64_t *next){
    unsigned char c[46],l[30],local_name[ZIP_NAME_MAX],extra[ZIP_EXTRA_MAX];
    if(!span(pos,sizeof(c),cd_end)||!bytes(d,pos,c,sizeof(c))||u32(c)!=CD_SIG)return false;
    uint16_t flags=u16(c+8U),method=u16(c+10U),name_len=u16(c+28U),extra_len=u16(c+30U),comment_len=u16(c+32U);
    /* Only method option bits1/2, data descriptor bit3, UTF8 bit11.
     * Encrypted, patched, strong/encrypted central and reserved flags held. */
    if((flags&~UINT16_C(0x080e))||u16(c+34U)||!name_len||name_len>ZIP_NAME_MAX||extra_len>ZIP_EXTRA_MAX||
       (method!=0U&&method!=8U&&method!=12U&&method!=14U)||
       (c[5]!=ZIP_OPSYS_DOS&&c[5]!=ZIP_OPSYS_UNIX))return false;
    if(c[5]==ZIP_OPSYS_UNIX){
        uint32_t kind=(u32(c+38U)>>16U)&0170000U;
        if(kind&&kind!=0100000U&&kind!=0040000U)return false;
    }
    uint64_t name_pos=pos+sizeof(c),extra_pos=name_pos+name_len;
    if(!span(name_pos,(uint64_t)name_len+extra_len+comment_len,cd_end)||
       !bytes(d,name_pos,d->name,name_len)||!raw_name(d->name,name_len,flags)||
       !bytes(d,extra_pos,extra,extra_len))return false;
    d->name[name_len]=0;
    zfields f={.size=u32(c+24U),.comp=u32(c+20U),.local=u32(c+42U)};
    f.size64=f.size==UINT32_MAX;f.comp64=f.comp==UINT32_MAX;f.local64=f.local==UINT32_MAX;
    if(!extras(extra,extra_len,&f)||!span(f.local,sizeof(l),d->cd)||
       !bytes(d,f.local,l,sizeof(l))||u32(l)!=LOCAL_SIG||u16(l+6U)!=flags||u16(l+8U)!=method||
       u16(l+26U)!=name_len)return false;
    uint16_t lnextra=u16(l+28U);uint64_t lnpos=f.local+sizeof(l);
    if(lnextra>ZIP_EXTRA_MAX||!span(lnpos,(uint64_t)name_len+lnextra,d->cd)||
       !bytes(d,lnpos,local_name,name_len)||memcmp(local_name,d->name,name_len)||
       !bytes(d,lnpos+name_len,extra,lnextra))return false;
    zfields local={.size=u32(l+22U),.comp=u32(l+18U)};
    local.size64=local.size==UINT32_MAX;local.comp64=local.comp==UINT32_MAX;
    if(!extras(extra,lnextra,&local))return false;
    bool desc=(flags&8U)!=0;uint32_t crc=u32(c+16U),lcrc=u32(l+14U);
    if(desc){
        if((lcrc&&lcrc!=crc)||(local.size&&local.size!=f.size)||(local.comp&&local.comp!=f.comp))return false;
    }else if(lcrc!=crc||local.size!=f.size||local.comp!=f.comp)return false;
    uint64_t data=lnpos+name_len+lnextra;
    if(!span(data,f.comp,d->cd))return false;
    *r=(record){.central=pos,.local=f.local,.data_end=data+f.comp,.comp=f.comp,.size=f.size,
        .crc=crc,.attrs=u32(c+38U),.method=method,.flags=flags,.name_len=name_len,.os=c[5],
        .descriptor=desc,.descriptor64=f.size64||f.comp64||local.size64||local.comp64};
    if(!vr_crypto_sha256(d->name,name_len,r->name_hash))return false;
    *next=extra_pos+extra_len+comment_len;return true;
}
static bool equal_record(const record *a,const record *b){
    return a->central==b->central&&a->local==b->local&&a->data_end==b->data_end&&
        a->comp==b->comp&&a->size==b->size&&a->crc==b->crc&&a->attrs==b->attrs&&a->method==b->method&&
        a->flags==b->flags&&a->name_len==b->name_len&&a->os==b->os&&a->descriptor==b->descriptor&&
        a->descriptor64==b->descriptor64&&!memcmp(a->name_hash,b->name_hash,32U);
}
static int local_order(const void *a,const void *b){
    const record *x=*(const record *const*)a,*y=*(const record *const*)b;
    return x->local<y->local?-1:x->local>y->local?1:0;
}
static bool descriptor(vr_zip_decoder *d,const record *r,uint64_t end){
    if(r->data_end>end)return false;
    uint64_t gap=end-r->data_end;
    if(!r->descriptor)return gap==0;
    size_t unsigned_len=r->descriptor64?20U:12U;
    if(gap!=unsigned_len&&gap!=unsigned_len+4U)return false;
    unsigned char b[24];
    if(!bytes(d,r->data_end,b,(size_t)gap))return false;
    size_t at=0;
    if(gap==unsigned_len+4U){if(u32(b)!=DESC_SIG)return false;at=4U;}
    if(u32(b+at)!=r->crc)return false;
    return r->descriptor64?(u64(b+at+4U)==r->comp&&u64(b+at+12U)==r->size):
        ((uint64_t)u32(b+at+4U)==r->comp&&(uint64_t)u32(b+at+8U)==r->size);
}
static bool complete_layout(vr_zip_decoder *d,uint64_t cd_end){
    record **sorted=calloc(d->count?d->count:1U,sizeof(*sorted));if(!sorted)return false;
    uint64_t pos=d->cd;bool ok=true;
    for(size_t i=0;i<d->count;++i){
        sorted[i]=&d->rows[i];
        if(!parse_entry(d,pos,cd_end,sorted[i],&pos)){ok=false;break;}
    }
    if(ok&&pos!=cd_end)ok=false;
    if(ok){
        qsort(sorted,d->count,sizeof(*sorted),local_order);
        if(d->count?sorted[0]->local!=0:d->cd!=0)ok=false;
        for(size_t i=0;ok&&i<d->count;++i){
            uint64_t end=i+1U<d->count?sorted[i+1U]->local:d->cd;
            if(end<=sorted[i]->local||!descriptor(d,sorted[i],end))ok=false;
            else sorted[i]->extent_end=end;
        }
    }
    free(sorted);return ok;
}
static bool libzip_match(vr_zip_decoder *d,size_t i,const record *r){
    zip_uint64_t index=(zip_uint64_t)i;
    const char *raw=zip_get_name(d->archive,index,ZIP_FL_ENC_RAW|ZIP_FL_UNCHANGED);
    const char *strict=zip_get_name(d->archive,index,ZIP_FL_ENC_STRICT|ZIP_FL_UNCHANGED);
    if(!raw||!strict||strnlen(raw,(size_t)r->name_len+1U)!=r->name_len||
       strnlen(strict,(size_t)r->name_len+1U)!=r->name_len||
       memcmp(raw,d->name,r->name_len)||memcmp(strict,d->name,r->name_len))return false;
    zip_stat_t st;zip_stat_init(&st);
    const zip_uint64_t fields=ZIP_STAT_INDEX|ZIP_STAT_SIZE|ZIP_STAT_COMP_SIZE|ZIP_STAT_CRC|ZIP_STAT_COMP_METHOD|ZIP_STAT_ENCRYPTION_METHOD;
    zip_uint8_t os=0;zip_uint32_t attrs=0;
    return !zip_stat_index(d->archive,index,ZIP_FL_UNCHANGED,&st)&&(st.valid&fields)==fields&&
        st.index==index&&st.size==r->size&&st.comp_size==r->comp&&st.crc==r->crc&&
        st.comp_method==r->method&&st.encryption_method==ZIP_EM_NONE&&
        !zip_file_get_external_attributes(d->archive,index,ZIP_FL_UNCHANGED,&os,&attrs)&&os==r->os&&attrs==r->attrs;
}
static vr_zip_owned_op uncertain(vr_zip_decoder *d){if(d)d->poisoned=true;return VR_ZIP_OWNED_UNCERTAIN;}
/* zip_fclose consumes file even when reporting read/close failure. No
 * stale retry. zip_discard consumes read-only archive without writing. */
static bool release_decoder(vr_zip_decoder *d){
    if(d->poisoned||!verify(d))return false;
    if(d->file){zip_file_t *f=d->file;d->file=NULL;if(zip_fclose(f)){d->poisoned=true;return false;}}
    if(d->archive){zip_discard(d->archive);d->archive=NULL;}
    if(d->pin>=0){int fd=d->pin;d->pin=-1;if(close(fd)){d->poisoned=true;return false;}}
    free(d->rows);free(d);return true;
}
vr_zip_owned_op vr_zip_decoder_open(const vr_zip_decoder_proof *p,bool owner,bool lock,int64_t deadline,
    const atomic_bool *cancel,vr_zip_decoder **out,size_t *count){
    if(!out||*out||!count)return VR_ZIP_OWNED_NO_EFFECT;
    *count=0;
    if(!zip_decoder_authority())return VR_ZIP_OWNED_NO_EFFECT;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");int64_t now=now_ms();
    if(!out||*out||!count||!p||!owner||!lock||!p->still_owned||!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))||
       now<0||now>=deadline||(cancel&&atomic_load(cancel))||!p->size||p->size>ZIP_WIRE_MAX)return VR_ZIP_OWNED_NO_EFFECT;
    if(!p->still_owned(p->owner_context,p->fd))return VR_ZIP_OWNED_UNCERTAIN;
    struct stat st;int flags=fcntl(p->fd,F_GETFL);
    if(flags<0||(flags&O_ACCMODE)!=O_RDONLY||(flags&O_PATH)||fstat(p->fd,&st)||!S_ISREG(st.st_mode)||
       st.st_uid!=geteuid()||(st.st_mode&0777U)!=0600U||st.st_nlink!=1||st.st_size<0||
       (uint64_t)st.st_dev!=p->dev||(uint64_t)st.st_ino!=p->ino||(uint64_t)st.st_size!=p->size||
       st.st_mtim.tv_sec!=p->mtime_sec||st.st_mtim.tv_nsec!=p->mtime_ns||
       st.st_ctim.tv_sec!=p->ctime_sec||st.st_ctim.tv_nsec!=p->ctime_ns||!mount_ok(p->fd,p->mount))
        return VR_ZIP_OWNED_UNCERTAIN;
    vr_zip_decoder *d=calloc(1,sizeof(*d));if(!d)return VR_ZIP_OWNED_NO_EFFECT;
    d->pin=fcntl(p->fd,F_DUPFD_CLOEXEC,0);if(d->pin<0){free(d);return VR_ZIP_OWNED_NO_EFFECT;}
    d->stamp=st;d->mount=p->mount;d->wire=p->size;d->deadline=deadline;d->cancel=cancel;
    d->owner=p->owner_context;d->still_owned=p->still_owned;
    uint64_t cd_end=0;
    if(!verify(d)||!directory(d,&d->count,&cd_end))goto failed;
    d->rows=calloc(d->count?d->count:1U,sizeof(*d->rows));
    if(!d->rows||!complete_layout(d,cd_end)||!active(d)||!verify(d))goto failed;
    /* libzip owns successful zip_fdopen descriptor. Failed open leaves
     * descriptor unchanged according to official API; close exactly once. */
    int read_fd=fcntl(d->pin,F_DUPFD_CLOEXEC,0);if(read_fd<0)goto failed;
    int err=0;d->archive=zip_fdopen(read_fd,ZIP_CHECKCONS,&err);
    if(!d->archive){if(close(read_fd))d->poisoned=true;goto failed;}
    zip_int64_t n=zip_get_num_entries(d->archive,ZIP_FL_UNCHANGED);
    if(n<0||(uint64_t)n!=d->count||!active(d)||!verify(d))goto failed;
    /* Cross-check every index before letting B142 create staging. */
    for(size_t i=0;i<d->count;++i){
        record r={0};uint64_t next=0;
        uint64_t expected=i+1U<d->count?d->rows[i+1U].central:d->cd_end;
        if(!parse_entry(d,d->rows[i].central,cd_end,&r,&next)||next!=expected||
           !equal_record(&r,&d->rows[i])||!descriptor(d,&r,d->rows[i].extent_end)||
           !libzip_match(d,i,&r))goto failed;
    }
    *out=d;*count=d->count;return VR_ZIP_OWNED_DONE;
failed:
    if(release_decoder(d))return VR_ZIP_OWNED_NO_EFFECT;
    *out=d;return uncertain(d);
}
vr_zip_owned_op vr_zip_decoder_metadata(vr_zip_decoder *d,size_t i,vr_zip_owned_metadata *out){
    if(out)memset(out,0,sizeof(*out));
    if(d&&d->poisoned)return VR_ZIP_OWNED_UNCERTAIN;
    if(!d||!out||i>=d->count||d->file)return VR_ZIP_OWNED_NO_EFFECT;
    if(!active(d)||!verify(d))return uncertain(d);
    uint64_t next=0;record r={0};
    /* Exact previously scanned directory/extent bounds and typed record
     * rechecked, including local name and descriptor, before each pass. */
    uint64_t expected=i+1U<d->count?d->rows[i+1U].central:d->cd_end;
    if(!parse_entry(d,d->rows[i].central,d->cd_end,&r,&next)||next!=expected||
       !equal_record(&r,&d->rows[i])||!descriptor(d,&r,d->rows[i].extent_end)||
       !libzip_match(d,i,&r)||!verify(d))return uncertain(d);
    bool dir=d->name[r.name_len-1U]=='/'||d->name[r.name_len-1U]=='\\';
    *out=(vr_zip_owned_metadata){.raw_name=d->name,.raw_len=r.name_len,
        .decoded_name=(const char*)d->name,.decoded_len=r.name_len,
        .local_offset=r.local,.compressed_size=r.comp,.size=r.size,.crc=r.crc,
        .unix_mode=r.os==ZIP_OPSYS_UNIX?r.attrs>>16U:0U,.method=r.method,.flags=r.flags,
        .directory=dir,.has_unix_mode=r.os==ZIP_OPSYS_UNIX,.metadata_verified=true};
    return VR_ZIP_OWNED_DONE;
}
vr_zip_owned_op vr_zip_decoder_member_open(vr_zip_decoder *d,size_t i){
    vr_zip_owned_metadata m={0};vr_zip_owned_op op=vr_zip_decoder_metadata(d,i,&m);
    if(op!=VR_ZIP_OWNED_DONE)return op;
    if(m.directory)return VR_ZIP_OWNED_NO_EFFECT;
    if(!active(d)||!verify(d))return uncertain(d);
    d->file=zip_fopen_index(d->archive,(zip_uint64_t)i,ZIP_FL_UNCHANGED);
    if(!d->file)return VR_ZIP_OWNED_NO_EFFECT;
    d->active_index=i;d->member_bytes=0;d->eof=false;return VR_ZIP_OWNED_DONE;
}
vr_zip_owned_op vr_zip_decoder_read(vr_zip_decoder *d,unsigned char *b,size_t cap,size_t *n,bool *eof){
    if(n)*n=0;if(eof)*eof=false;
    if(d&&d->poisoned)return VR_ZIP_OWNED_UNCERTAIN;
    if(!d||!b||!cap||cap>ZIP_READ_MAX||!n||!eof||!d->file||d->eof)return VR_ZIP_OWNED_NO_EFFECT;
    if(!active(d)||!verify(d))return uncertain(d);
    zip_int64_t got=zip_fread(d->file,b,(zip_uint64_t)cap);
    if(got<0||(uint64_t)got>cap||!active(d)||!verify(d))return uncertain(d);
    if((uint64_t)got>d->rows[d->active_index].size-d->member_bytes)return uncertain(d);
    d->member_bytes+=(uint64_t)got;
    if(!got){
        if(d->member_bytes!=d->rows[d->active_index].size)return uncertain(d);
        d->eof=true;*eof=true;
    }else *n=(size_t)got;
    return VR_ZIP_OWNED_DONE;
}
vr_zip_owned_op vr_zip_decoder_member_close(vr_zip_decoder *d){
    if(d&&d->poisoned)return VR_ZIP_OWNED_UNCERTAIN;
    if(!d||!d->file||!d->eof)return VR_ZIP_OWNED_NO_EFFECT;
    if(!verify(d))return uncertain(d);
    zip_file_t *f=d->file;d->file=NULL;
    if(zip_fclose(f)||!verify(d))return uncertain(d);
    return VR_ZIP_OWNED_DONE;
}
void vr_zip_decoder_retain_uncertain(vr_zip_decoder *d){if(d){d->poisoned=true;d->cancel=NULL;}}
bool vr_zip_decoder_close(vr_zip_decoder **out){
    if(!out||!*out)return false;
    if(!release_decoder(*out))return false;
    *out=NULL;return true;
}
#else
vr_zip_owned_op vr_zip_decoder_open(const vr_zip_decoder_proof *p,bool owner,bool lock,int64_t deadline,
    const atomic_bool *cancel,vr_zip_decoder **out,size_t *count){
    (void)p;(void)owner;(void)lock;(void)deadline;(void)cancel;
    if(out&&!*out&&count)*count=0;
    (void)zip_decoder_authority();return VR_ZIP_OWNED_NO_EFFECT;
}
vr_zip_owned_op vr_zip_decoder_metadata(vr_zip_decoder *d,size_t i,vr_zip_owned_metadata *o){
    (void)d;(void)i;(void)o;return VR_ZIP_OWNED_NO_EFFECT;
}
vr_zip_owned_op vr_zip_decoder_member_open(vr_zip_decoder *d,size_t i){(void)d;(void)i;return VR_ZIP_OWNED_NO_EFFECT;}
vr_zip_owned_op vr_zip_decoder_read(vr_zip_decoder *d,unsigned char *b,size_t cap,size_t *n,bool *eof){
    (void)d;(void)b;(void)cap;if(n)*n=0;if(eof)*eof=false;return VR_ZIP_OWNED_NO_EFFECT;
}
vr_zip_owned_op vr_zip_decoder_member_close(vr_zip_decoder *d){(void)d;return VR_ZIP_OWNED_NO_EFFECT;}
bool vr_zip_decoder_close(vr_zip_decoder **d){(void)d;return false;}
void vr_zip_decoder_retain_uncertain(vr_zip_decoder *d){(void)d;}
#endif
