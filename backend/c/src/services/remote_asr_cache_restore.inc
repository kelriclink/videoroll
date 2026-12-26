/* B248 pre-provider revision-8 cached window restore. No independent
 * public DTO or mint; the existing one-use owner may probe only once. */
static bool cache_authority(void){return false;}
#include <sys/vfs.h>
#include <linux/magic.h>
/* Exact serde object fields; duplicate declared fields are invalid while
 * unknown fields are ignored. Positional struct shapes remain HELD. */
static norm_cache_state cache_fields(yyjson_val *v,const char *const *names,size_t count,yyjson_val **fields){
    if(!yyjson_is_obj(v))return yyjson_is_arr(v)?CACHE_HELD:CACHE_EXISTING_MISS;
    yyjson_val *key,*value;size_t i,max;
    yyjson_obj_foreach(v,i,max,key,value){
        for(size_t j=0;j<count;++j)if(yyjson_get_len(key)==strlen(names[j])&&
           !memcmp(yyjson_get_str(key),names[j],yyjson_get_len(key))){
            if(fields[j])return CACHE_EXISTING_MISS;fields[j]=value;break;
        }
    }return CACHE_RESTORED;
}
static bool cache_uint(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_uint(v))return false;*out=yyjson_get_uint(v);return true;
}
static bool cache_optional_number(yyjson_val *v,norm_optional *out){
    *out=(norm_optional){0};if(!v||yyjson_is_null(v))return true;
    if(!norm_number(v,&out->value))return false;out->present=true;return true;
}
static norm_cache_state cache_string(yyjson_val *v,bool optional,char **out){
    if(optional&&(!v||yyjson_is_null(v))){*out=NULL;return CACHE_RESTORED;}
    if(!yyjson_is_str(v))return CACHE_EXISTING_MISS;
    *out=norm_string(v,0);return *out?CACHE_RESTORED:CACHE_HELD;
}
static norm_cache_state cache_cue(yyjson_val *row,norm_cue *cue){
    static const char *const names[]={"start_ms","end_ms","text","secondary_text","confidence"};
    yyjson_val *f[5]={0};norm_cache_state code=cache_fields(row,names,5,f);if(code!=CACHE_RESTORED)return code;
    if(!cache_uint(f[0],&cue->start_ms)||!cache_uint(f[1],&cue->end_ms)||
       !cache_optional_number(f[4],&cue->confidence))return CACHE_EXISTING_MISS;
    code=cache_string(f[2],false,&cue->text);if(code!=CACHE_RESTORED)return code;
    return cache_string(f[3],true,&cue->secondary_text);
}
static norm_cache_state cache_word(yyjson_val *row,norm_word *word,size_t ordinal){
    static const char *const names[]={"start","end","text","probability"};
    yyjson_val *f[4]={0};norm_cache_state code=cache_fields(row,names,4,f);if(code!=CACHE_RESTORED)return code;
    norm_optional p={0};vr_semantic_word *w=&word->word;
    if(!norm_number(f[0],&w->start)||!norm_number(f[1],&w->end)||!yyjson_is_str(f[2])||
       !cache_optional_number(f[3],&p))return CACHE_EXISTING_MISS;
    w->text=yyjson_get_str(f[2]);w->bytes=yyjson_get_len(f[2]);size_t lo,hi,scalars,nonwhite;bool ascii;
    if(w->bytes>VR_SEMANTIC_MAX_WORD_BYTES||!norm_bounds(w->text,w->bytes,&lo,&hi,&scalars,&nonwhite,&ascii))return CACHE_HELD;
    w->has_probability=p.present;w->probability=p.value;word->ordinal=ordinal;
    /* Cached serde fields are not provider words: preserve even unusual
     * finite times/probability and empty text; no clamp/regroup here. */
    return CACHE_RESTORED;
}
static void cache_payload_clear(vr_remote_asr_normalized *n){
    for(size_t i=0;i<n->cue_count;++i){free(n->cues[i].text);free(n->cues[i].secondary_text);}
    free(n->cues);n->cues=NULL;n->cue_count=0;
    free(n->vad_spans);n->vad_spans=NULL;n->vad_span_count=0;
    free(n->language);n->language=NULL;n->word_count=0;n->has_words=false;
    yyjson_doc_free(n->cache_doc);n->cache_doc=NULL;
    memset(n->words,0,sizeof(n->words));
}
/* Raw checkpoint JSON is typed directly, unlike B198's canonical Value.
 * Exact serde defaults and no semantic validation not present in Rust.
 * Only same-hash remote subset, legacy rewrite remains held. */
static norm_cache_state cache_decode(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o){
    static const char *const names[]={"revision","fingerprint","offset_ms","cues","words","vad_spans","language"};
    yyjson_val *f[7]={0};norm_cache_state code=cache_fields(yyjson_doc_get_root(n->cache_doc),names,7,f);
    if(code!=CACHE_RESTORED)return code;
    uint64_t revision,offset;
    if(!cache_uint(f[0],&revision)||revision>UINT32_MAX||!yyjson_is_str(f[1])||!cache_uint(f[2],&offset)||!yyjson_is_arr(f[3]))
        return CACHE_EXISTING_MISS;
    if(revision!=8||offset!=norm_u64(round(o->window_start*1000.0)))return CACHE_EXISTING_MISS;
    if(!checkpoint_text(f[1],o->checkpoint_fingerprint))return CACHE_EXISTING_MISS;
    size_t count=yyjson_arr_size(f[3]);if(count>NORM_SEGMENTS)return CACHE_HELD;
    if(count){n->cues=calloc(count,sizeof(*n->cues));if(!n->cues)return CACHE_HELD;}
    size_t i,max;yyjson_val *row;
    yyjson_arr_foreach(f[3],i,max,row){
        n->cue_count=i+1; /* include current partially allocated row in cleanup */
        code=cache_cue(row,&n->cues[i]);if(code!=CACHE_RESTORED)return code;
    }
    if(f[4]&&!yyjson_is_null(f[4])){
        if(!yyjson_is_arr(f[4]))return CACHE_EXISTING_MISS;
        count=yyjson_arr_size(f[4]);if(count>NORM_WORDS)return CACHE_HELD;
        n->has_words=true;
        yyjson_arr_foreach(f[4],i,max,row){
            code=cache_word(row,&n->words[i],i);if(code!=CACHE_RESTORED)return code;
            n->word_count=i+1;
        }
    }
    if(f[5]){
        if(!yyjson_is_arr(f[5]))return CACHE_EXISTING_MISS;
        count=yyjson_arr_size(f[5]);if(count>VR_ASR_TIMING_MAX_SPANS)return CACHE_HELD;
        if(count){n->vad_spans=calloc(count,sizeof(*n->vad_spans));if(!n->vad_spans)return CACHE_HELD;}
        yyjson_arr_foreach(f[5],i,max,row){
            if(!yyjson_is_arr(row)||yyjson_arr_size(row)!=2||
               !cache_uint(yyjson_arr_get(row,0),&n->vad_spans[i].start_ms)||
               !cache_uint(yyjson_arr_get(row,1),&n->vad_spans[i].end_ms))return CACHE_EXISTING_MISS;
            n->vad_span_count=i+1;
        }
    }
    return cache_string(f[6],true,&n->language);
}
static bool cache_depth(const char *s,size_t n){
    unsigned depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i){
        if(quote){
            if(escape)escape=false;else if(s[i]=='\\')escape=true;else if(s[i]=='"')quote=false;
        }else if(s[i]=='"')quote=true;
        else if(s[i]=='['||s[i]=='{'){if(++depth>127U)return false;}
        else if(s[i]==']'||s[i]=='}'){if(depth)--depth;}
    }return true; /* syntax validation is separate */
}
static norm_cache_state cache_parse(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o,const char *body,size_t bytes){
    if(!cache_depth(body,bytes))return CACHE_HELD;
    yyjson_read_err err={0};
    n->cache_doc=yyjson_read_opts((char *)body,bytes,0U,NULL,&err);
    if(!n->cache_doc){
        if(!bytes||err.code==YYJSON_READ_ERROR_EMPTY_CONTENT||err.code==YYJSON_READ_ERROR_UNEXPECTED_END||
           err.code==YYJSON_READ_ERROR_UNEXPECTED_CHARACTER||err.code==YYJSON_READ_ERROR_JSON_STRUCTURE||
           err.code==YYJSON_READ_ERROR_LITERAL)return CACHE_EXISTING_MISS;
        return CACHE_HELD;
    }
    return cache_decode(n,o);
}
static bool cache_same_inode(const struct stat *a,const struct stat *b){
    return S_ISREG(b->st_mode)&&b->st_nlink==1&&a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&
        a->st_size==b->st_size&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool cache_named(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o,const struct stat *expected){
    struct stat s;
    return checkpoint_workspace(n,o)&&
        !fstatat(o->checkpoint_workspace_fd,n->checkpoint_name,&s,AT_SYMLINK_NOFOLLOW)&&cache_same_inode(expected,&s);
}
static bool cache_pin_mount(const vr_remote_asr_wire_owner *o,int fd){
    struct statx x={0};
    return !statx(fd,"",AT_EMPTY_PATH|AT_STATX_SYNC_AS_STAT,STATX_MNT_ID,&x)&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==o->checkpoint_workspace_mount;
}
static bool cache_pin_same(const vr_remote_asr_wire_owner *o,int fd,const struct stat *expected){
    struct stat s;
    return fd>=0&&!fstat(fd,&s)&&cache_same_inode(expected,&s)&&cache_pin_mount(o,fd);
}
/* The only allowed reopen follows the kernel procfd link for the exact
 * O_PATH regular pin; never open the arbitrary checkpoint directory entry
 * for reading before its type is known. Compare current procfd directory
 * against the independently registered procfs inode/mount and process. */
static bool cache_proc(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o){
    struct statfs fs;
    if(!o->checkpoint_proc_owned||!o->checkpoint_fd_table_exclusive||
       o->checkpoint_proc_pid!=getpid()||o->lease_owner->original_worker_pid!=getpid()||
       !checkpoint_dir_identity(o->checkpoint_proc_fd,o->checkpoint_proc_dev,o->checkpoint_proc_ino,o->checkpoint_proc_mount)||
       fstatfs(o->checkpoint_proc_fd,&fs)||fs.f_type!=PROC_SUPER_MAGIC)return false;
    int probe=open("/proc/self/fd",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(probe<0)return false;
    bool ok=checkpoint_dir_identity(probe,o->checkpoint_proc_dev,o->checkpoint_proc_ino,o->checkpoint_proc_mount)&&
        !fstatfs(probe,&fs)&&fs.f_type==PROC_SUPER_MAGIC;
    if(close(probe)){n->cache_proc_failed_close_fd=probe;return false;}
    return ok;
}
/* Existing typed invalid/stale file is a known MISS, but B237 only supports
 * fresh absent write: do not rerun provider until replacement is qualified. */
static vr_remote_asr_normalized *cache_probe(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o,
    const atomic_bool *cancel){
    if(!cache_authority()||!thread_owner(a)||!o||a->terminal||a->poisoned||a->locked||a->running||a->session||
       a->sequence||a->wire_claimed_sequence||o->admission!=a||o->lease_owner!=a->owner||
       !atomic_load(&o->consumed)||!o->normalized_options_owned||!o->normalized_window_owned||
       !isfinite(o->audio_duration)||o->audio_duration<=0||o->audio_duration>65536||
       !isfinite(o->max_segment_seconds)||o->max_segment_seconds<1||o->max_segment_seconds>30||
       o->max_segment_chars<10||o->max_segment_chars>500||
       !isfinite(o->source_duration)||o->source_duration<=0||!isfinite(o->window_start)||
       o->window_start<0||o->window_start>=o->source_duration||
       norm_u64(o->source_duration*1000.0)>UINT64_MAX/2||
       !checkpoint_identity(o)||!live(a->deadline,cancel))return NULL;
    vr_remote_asr_normalized *n=calloc(1,sizeof(*n));if(!n)return NULL;
    n->cache_state=CACHE_HELD;n->checkpoint_retained_fd=-1;n->checkpoint_walk_failed_close_fd=-1;
    n->checkpoint_walk_retained_fd=-1;n->checkpoint_temp_failed_close_fd=-1;n->cache_failed_close_fd=-1;
    n->cache_pin_failed_close_fd=-1;n->cache_proc_failed_close_fd=-1;n->cache_pin_retained_fd=-1;
    char work[128];const vr_native_subtitle_lease *l=&a->owner->lease;
    int w=snprintf(work,sizeof(work),"v2/sub/%s/%s/work",l->task_id,l->job_id);
    int q=snprintf(n->checkpoint_name,sizeof(n->checkpoint_name),"asr-%05zu.json",o->checkpoint_index);
    if(w<0||(size_t)w>=sizeof(work)||q<0||(size_t)q>=sizeof(n->checkpoint_name)||
       !o->checkpoint_workspace_key||strcmp(work,o->checkpoint_workspace_key)||
       !o->source_video_key||!*o->source_video_key||strnlen(o->source_video_key,1025U)>1024U)return n;
    if(!checkpoint_workspace(n,o)){
        if(n->checkpoint_walk_uncertain)n->cache_state=CACHE_UNCERTAIN;
        return n;
    }
    int dir=o->checkpoint_workspace_fd,pin=openat(dir,n->checkpoint_name,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;
    if(pin<0){
        if(errno==ENOENT){
            if(!checkpoint_workspace(n,o)){if(n->checkpoint_walk_uncertain)n->cache_state=CACHE_UNCERTAIN;return n;}
            if(checkpoint_path_missing(dir,n->checkpoint_name)&&live(a->deadline,cancel))n->cache_state=CACHE_ABSENT;
        }
        return n;
    }
    struct stat before,after;char *body=NULL;size_t bytes=0;bool complete=false;
    if(fstat(pin,&before)||!S_ISREG(before.st_mode)||before.st_nlink!=1||before.st_size<0||
       (uint64_t)before.st_size>CHECKPOINT_BODY_MAX||!cache_pin_mount(o,pin))goto finish;
    n->checkpoint_dev=(uint64_t)before.st_dev;n->checkpoint_ino=(uint64_t)before.st_ino;
    if(!cache_named(n,o,&before)){if(n->checkpoint_walk_uncertain)goto unknown;goto finish;}
    if(!cache_proc(n,o)){
        if(n->cache_proc_failed_close_fd>=0)goto unknown;
        goto finish;
    }
    if(!cache_pin_same(o,pin,&before)||!live(a->deadline,cancel))goto finish;
    char pin_name[32];int pin_len=snprintf(pin_name,sizeof(pin_name),"%d",pin);
    if(pin_len<0||(size_t)pin_len>=sizeof(pin_name))goto finish;
    fd=openat(o->checkpoint_proc_fd,pin_name,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)goto finish;
    int flags=fcntl(fd,F_GETFL);
    if(flags<0||(flags&O_PATH)||(flags&O_ACCMODE)!=O_RDONLY||
       !cache_pin_same(o,fd,&before)||!cache_pin_same(o,pin,&before))goto finish;
    bytes=(size_t)before.st_size;body=malloc(bytes+1U);if(!body)goto finish;
    size_t used=0;
    while(used<bytes){
        if(!live(a->deadline,cancel))goto finish;
        ssize_t r=read(fd,body+used,bytes-used);
        if(r<0&&errno==EINTR)continue;
        if(r<=0||(size_t)r>bytes-used)goto finish;used+=(size_t)r;
    }
    unsigned char extra;ssize_t tail;
    do{if(!live(a->deadline,cancel))goto finish;tail=read(fd,&extra,1);}while(tail<0&&errno==EINTR);
    if(tail!=0||fstat(fd,&after)||!cache_same_inode(&before,&after)||!cache_pin_same(o,fd,&before)||
       !cache_pin_same(o,pin,&before)||!cache_named(n,o,&before)){
        if(n->checkpoint_walk_uncertain)goto unknown;
        goto finish;
    }
    body[bytes]=0;complete=true;
finish:
    if(fd>=0){int closing=fd;fd=-1;if(close(closing)){n->cache_failed_close_fd=closing;goto unknown;}}
    if(complete){
        /* Keep the original O_PATH inode pinned until after read close. */
        if(!cache_pin_same(o,pin,&before)||!cache_named(n,o,&before)){
            if(n->checkpoint_walk_uncertain)goto unknown;complete=false;
        }
    }
    {int closing=pin;pin=-1;if(close(closing)){n->cache_pin_failed_close_fd=closing;goto unknown;}}
    if(complete&&!cache_named(n,o,&before)){
        if(n->checkpoint_walk_uncertain)goto unknown;complete=false;
    }
    if(complete&&live(a->deadline,cancel)){
        unsigned char digest[32];
        if(vr_crypto_sha256((const unsigned char *)body,bytes,digest)){
            checkpoint_digest_hex(digest,sizeof(digest),n->checkpoint_body_sha256);
            n->cache_state=cache_parse(n,o,body,bytes);
        }
    }
    free(body);body=NULL;
    if(n->cache_state!=CACHE_RESTORED){cache_payload_clear(n);return n;}
    /* Original cached read bypasses provider; retain the stronger exact
     * current owner/lease guard before releasing any cached result. */
    if(!live(a->deadline,cancel)||!connect_session(a,a->deadline,cancel)){
        n->cache_state=CACHE_HELD;cache_payload_clear(n);return n;
    }
    bool held=false;db_outcome checked=lease(a,sublimit(a->deadline,5000U),cancel,&held);
    if(checked!=DB_OK)goto unknown;
    /* Conservative same registered source proof as B237's fresh writer.
     * Filesystem-derived source hash remains outside this slice. */
    PGresult *source=NULL;
    if(held){
        db_outcome source_rc=query(a,"SELECT sha256 FROM public.assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind='video_raw'::public.asset_kind ORDER BY created_at DESC LIMIT 1",
            2,(const char *const[]){l->task_id,o->source_video_key},sublimit(a->deadline,5000U),cancel,&source);
        if(source_rc!=DB_OK){if(source)PQclear(source);goto unknown;}
        held=source&&PQresultStatus(source)==PGRES_TUPLES_OK&&PQnfields(source)==1&&field(source,0,o->source_video_sha256);
        if(source)PQclear(source);
    }
    close_no_lock(a);
    if(!held||!live(a->deadline,cancel)||!cache_named(n,o,&before)||!live(a->deadline,cancel)){
        if(n->checkpoint_walk_uncertain)goto unknown;
        n->cache_state=CACHE_HELD;cache_payload_clear(n);return n;
    }
    n->window_state=WINDOW_READY;n->timing_state=TIMING_READY;n->checkpoint_state=CHECKPOINT_RESTORED;
    return n;
unknown:
    free(body);n->checkpoint_retained_fd=fd;n->cache_pin_retained_fd=pin;n->cache_state=CACHE_UNCERTAIN;
    cache_payload_clear(n);return n;
}
