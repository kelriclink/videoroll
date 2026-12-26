/* B237 actual rev8 checkpoint path. Only called inside the accepted
 * B198/B218/B226/B232 receipt. No public caller or independent mint. */
#include "videoroll/crypto.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <linux/fs.h>

#define CHECKPOINT_ID_MAX (1024U*1024U)
#define CHECKPOINT_BODY_MAX (32U*1024U*1024U)
static bool checkpoint_authority(void){return false;}
static bool checkpoint_hex(const char *s){
    if(!s||strnlen(s,65U)!=64U)return false;
    for(size_t i=0;i<64U;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static void checkpoint_digest_hex(const unsigned char *p,size_t count,char *dst){
    static const char h[]="0123456789abcdef";
    for(size_t i=0;i<count;++i){dst[2*i]=h[p[i]>>4];dst[2*i+1]=h[p[i]&15U];}dst[2*count]=0;
}
static bool checkpoint_text(yyjson_val *v,const char *expected){
    if(!expected)return yyjson_is_null(v);
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(expected)&&
        !memcmp(yyjson_get_str(v),expected,yyjson_get_len(v));
}
static bool checkpoint_uint(yyjson_val *v,uint64_t expected){
    return yyjson_is_uint(v)&&yyjson_get_uint(v)==expected;
}
static bool checkpoint_num(yyjson_val *v,double expected){
    return yyjson_is_num(v)&&yyjson_get_num(v)==expected;
}
/* Exact original serializer bytes are an owner proof, not generated here.
 * Verify the SHA and independent geometry/model/source fields. For this
 * remote lane the semantic identity is the legacy identity (no OpenVINO
 * field removal); other identity modes are not guessed. */
static bool checkpoint_identity(const vr_remote_asr_wire_owner *o){
    if(!o->checkpoint_identity_owned||!checkpoint_hex(o->checkpoint_fingerprint)||
       !checkpoint_hex(o->checkpoint_legacy_fingerprint)||!checkpoint_hex(o->source_video_sha256)||
       strcmp(o->checkpoint_fingerprint,o->checkpoint_legacy_fingerprint)||
       !o->checkpoint_identity_json||!o->checkpoint_identity_length||
       o->checkpoint_identity_length>CHECKPOINT_ID_MAX||!o->source_video_key||
       !o->original_config_endpoint||strnlen(o->original_config_endpoint,8193U)>8192U||!o->model||!o->language||
       !isfinite(o->checkpoint_window_seconds)||!isfinite(o->checkpoint_overlap_seconds))return false;
    double window=0,overlap=0;
    if(o->kind==VR_REMOTE_ASR_EXTERNAL)window=o->source_duration;
    else if(o->kind==VR_REMOTE_ASR_CLOUDFLARE)window=30;
    else if(o->kind==VR_REMOTE_ASR_GROQ){window=45;overlap=5;}
    else return false;
    if(window!=o->checkpoint_window_seconds||overlap!=o->checkpoint_overlap_seconds||
       window<=overlap||o->checkpoint_index>99999U||
       (double)o->checkpoint_index*(window-overlap)!=o->window_start||
       fmin(window,o->source_duration-o->window_start)!=o->audio_duration)return false;
    unsigned char hash[32];char hex[65];
    if(!vr_crypto_sha256((const unsigned char*)o->checkpoint_identity_json,o->checkpoint_identity_length,hash))return false;
    checkpoint_digest_hex(hash,sizeof(hash),hex);
    if(strcmp(hex,o->checkpoint_fingerprint))return false;
    yyjson_doc *d=yyjson_read(o->checkpoint_identity_json,o->checkpoint_identity_length,0U);if(!d)return false;
    yyjson_val *v=yyjson_doc_get_root(d),*options=norm_get(v,"asr_request_options");
    bool ok=yyjson_is_obj(v)&&checkpoint_uint(norm_get(v,"checkpoint_version"),10)&&
        checkpoint_uint(norm_get(v,"timing_refine_revision"),2)&&checkpoint_uint(norm_get(v,"semantic_word_revision"),2)&&
        checkpoint_uint(norm_get(v,"local_word_revision"),3)&&checkpoint_uint(norm_get(v,"cuda_asr_runtime_revision"),6)&&
        checkpoint_text(norm_get(v,"video_sha256"),o->source_video_sha256)&&checkpoint_text(norm_get(v,"model"),o->model)&&
        checkpoint_text(norm_get(v,"asr_endpoint"),o->original_config_endpoint)&&yyjson_is_null(norm_get(v,"local_asr"))&&
        options&&(o->kind!=VR_REMOTE_ASR_EXTERNAL||!yyjson_is_null(options))&&
        checkpoint_text(norm_get(v,"language"),o->language)&&
        checkpoint_uint(norm_get(v,"duration_ms"),norm_u64(round(o->source_duration*1000.0)))&&
        checkpoint_num(norm_get(v,"window_seconds"),window)&&checkpoint_num(norm_get(v,"overlap_seconds"),overlap)&&
        yyjson_is_bool(norm_get(v,"cloudflare_asr"))&&
        yyjson_get_bool(norm_get(v,"cloudflare_asr"))==(o->kind==VR_REMOTE_ASR_CLOUDFLARE);
    yyjson_doc_free(d);return ok;
}
static bool checkpoint_cue(yyjson_mut_doc *d,yyjson_mut_val *arr,const norm_cue *c){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",c->start_ms)||
       !yyjson_mut_obj_add_uint(d,v,"end_ms",c->end_ms)||
       !yyjson_mut_obj_add_strncpy(d,v,"text",c->text,strlen(c->text))||
       !yyjson_mut_obj_add_null(d,v,"secondary_text"))return false;
    if(c->confidence.present&&!yyjson_mut_obj_add_real(d,v,"confidence",c->confidence.value))return false;
    return yyjson_mut_arr_add_val(arr,v);
}
static bool checkpoint_word(yyjson_mut_doc *d,yyjson_mut_val *arr,const vr_semantic_word *w){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_real(d,v,"start",w->start)||!yyjson_mut_obj_add_real(d,v,"end",w->end)||
       !yyjson_mut_obj_add_strncpy(d,v,"text",w->text,w->bytes))return false;
    if(w->has_probability){if(!yyjson_mut_obj_add_real(d,v,"probability",w->probability))return false;}
    else if(!yyjson_mut_obj_add_null(d,v,"probability"))return false;
    return yyjson_mut_arr_add_val(arr,v);
}
static char *checkpoint_encode(const vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o,size_t *bytes){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *root=yyjson_mut_obj(d),*cues=yyjson_mut_arr(d),*words=NULL,*spans=yyjson_mut_arr(d);
    char *body=NULL;if(!root||!cues||!spans)goto done;
    if(!yyjson_mut_obj_add_uint(d,root,"revision",8)||
       !yyjson_mut_obj_add_strncpy(d,root,"fingerprint",o->checkpoint_fingerprint,64)||
       !yyjson_mut_obj_add_uint(d,root,"offset_ms",norm_u64(round(o->window_start*1000.0))))goto done;
    for(size_t i=0;i<n->cue_count;++i)if(!checkpoint_cue(d,cues,&n->cues[i]))goto done;
    if(!yyjson_mut_obj_add_val(d,root,"cues",cues))goto done;
    if(n->has_words){
        words=yyjson_mut_arr(d);if(!words)goto done;
        for(size_t i=0;i<n->word_count;++i)if(!checkpoint_word(d,words,&n->words[i].word))goto done;
        if(!yyjson_mut_obj_add_val(d,root,"words",words))goto done;
    }else if(!yyjson_mut_obj_add_null(d,root,"words"))goto done;
    for(size_t i=0;i<n->vad_span_count;++i){
        yyjson_mut_val *pair=yyjson_mut_arr(d);
        if(!pair||!yyjson_mut_arr_add_uint(d,pair,n->vad_spans[i].start_ms)||
           !yyjson_mut_arr_add_uint(d,pair,n->vad_spans[i].end_ms)||!yyjson_mut_arr_add_val(spans,pair))goto done;
    }
    if(!yyjson_mut_obj_add_val(d,root,"vad_spans",spans))goto done;
    if(n->language){if(!yyjson_mut_obj_add_strncpy(d,root,"language",n->language,strlen(n->language)))goto done;}
    else if(!yyjson_mut_obj_add_null(d,root,"language"))goto done;
    yyjson_mut_doc_set_root(d,root);
    body=yyjson_mut_write(d,0U,bytes);
    if(body&&*bytes>CHECKPOINT_BODY_MAX){free(body);body=NULL;*bytes=0;}
done:yyjson_mut_doc_free(d);return body;
}
static bool checkpoint_dir_identity(int fd,uint64_t dev,uint64_t ino,uint64_t mount){
    struct stat s;struct statx x={0};
    return fd>=0&&!fstat(fd,&s)&&S_ISDIR(s.st_mode)&&(uint64_t)s.st_dev==dev&&(uint64_t)s.st_ino==ino&&
        !statx(fd,"",AT_EMPTY_PATH|AT_STATX_SYNC_AS_STAT,STATX_MNT_ID,&x)&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==mount;
}
static bool checkpoint_workspace(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o){
    if(n->checkpoint_walk_uncertain||!o->checkpoint_workspace_owned||!o->checkpoint_writer_exclusive||!o->checkpoint_local_filesystem||!o->lease_owner||
       !checkpoint_dir_identity(o->checkpoint_root_fd,o->checkpoint_root_dev,o->checkpoint_root_ino,o->checkpoint_root_mount)||
       !checkpoint_dir_identity(o->checkpoint_workspace_fd,o->checkpoint_workspace_dev,o->checkpoint_workspace_ino,o->checkpoint_workspace_mount))return false;
    const vr_native_subtitle_lease *l=&o->lease_owner->lease;
    if(!uuid(l->task_id)||!uuid(l->job_id))return false;
    /* Rewalk only canonical original layout from the independently pinned
     * storage root. A moved/unlinked workspace fd is not path authority. */
    const char *parts[]={"v2","sub",l->task_id,l->job_id,"work"};
    int parent=o->checkpoint_root_fd;bool ok=true;
    for(size_t i=0;i<sizeof(parts)/sizeof(parts[0]);++i){
        int next=openat(parent,parts[i],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if(parent!=o->checkpoint_root_fd&&close(parent)){
            n->checkpoint_walk_uncertain=true;n->checkpoint_walk_failed_close_fd=parent;
            n->checkpoint_walk_retained_fd=next; /* do not retry or close next after ambiguity */
            return false;
        }
        if(next<0)return false;parent=next;
    }
    ok=checkpoint_dir_identity(parent,o->checkpoint_workspace_dev,o->checkpoint_workspace_ino,o->checkpoint_workspace_mount);
    if(close(parent)){
        n->checkpoint_walk_uncertain=true;n->checkpoint_walk_failed_close_fd=parent;return false;
    }
    return ok;
}
static bool checkpoint_path_missing(int dir,const char *name){
    struct stat st;return fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW)==-1&&errno==ENOENT;
}
static bool checkpoint_inode(vr_remote_asr_normalized *n,const vr_remote_asr_wire_owner *o,const char *name,const struct stat *expected){
    struct stat s;
    return checkpoint_workspace(n,o)&&!fstatat(o->checkpoint_workspace_fd,name,&s,AT_SYMLINK_NOFOLLOW)&&
        S_ISREG(s.st_mode)&&s.st_nlink==1&&s.st_dev==expected->st_dev&&s.st_ino==expected->st_ino&&
        s.st_size==expected->st_size&&s.st_uid==expected->st_uid&&s.st_gid==expected->st_gid&&s.st_mode==expected->st_mode&&
       s.st_mtim.tv_sec==expected->st_mtim.tv_sec&&s.st_mtim.tv_nsec==expected->st_mtim.tv_nsec;
}
static bool checkpoint_command(vr_remote_asr_admission *a,const char *sql,const char *tag,
    PGTransactionStatusType before,PGTransactionStatusType after,int64_t end){
    PGresult *r=NULL;db_outcome rc=query_phase(a,sql,0,NULL,end,NULL,&r,before,after);
    bool ok=rc==DB_OK&&r&&PQresultStatus(r)==PGRES_COMMAND_OK&&!strcmp(PQcmdStatus(r),tag);
    if(r)PQclear(r);return ok;
}
/* 1 exact locked row, 0 proven missing or explicitly allowed business
 * mismatch; an impossible different UUID is uncertain. */
typedef enum {CHECKPOINT_ROW_UUID,CHECKPOINT_ROW_DIGEST,CHECKPOINT_ROW_BOOL} checkpoint_row_kind;
static int checkpoint_row(vr_remote_asr_admission *a,const char *sql,int argc,const char *const *argv,
    const char *expected,checkpoint_row_kind kind,int64_t end){
    PGresult *r=NULL;db_outcome rc=query_phase(a,sql,argc,argv,end,NULL,&r,PQTRANS_INTRANS,PQTRANS_INTRANS);
    int result=-1;
    if(rc==DB_OK&&r&&PQresultStatus(r)==PGRES_TUPLES_OK&&PQnfields(r)==1){
        if(PQntuples(r)==0)result=0;
        else if(field(r,0,expected))result=1;
        else if(kind==CHECKPOINT_ROW_DIGEST&&PQntuples(r)==1&&!PQgetisnull(r,0,0))result=0;
        else if(kind==CHECKPOINT_ROW_BOOL&&field(r,0,"false"))result=0;
    }
    if(r)PQclear(r);return result;
}
/* Unknown effect keeps original admission, writer domain and exact temp/
 * installed inode evidence. Never reissue, rename back, or infer commit. */
static norm_checkpoint_state checkpoint_write(vr_remote_asr_normalized *n,vr_remote_asr_admission *a,
        const vr_remote_asr_wire_owner *o,const atomic_bool *cancel){
    if(!checkpoint_authority()||!n||n->timing_state!=TIMING_READY||n->checkpoint_state!=CHECKPOINT_NONE||
       !thread_owner(a)||!a->terminal||a->poisoned||a->locked||a->running||a->session||
       o->admission!=a||o->lease_owner!=a->owner||!o->checkpoint_cache_miss_owned||
       !checkpoint_identity(o)||!live(a->deadline,cancel))return CHECKPOINT_HELD;
    n->checkpoint_retained_fd=-1;n->checkpoint_walk_failed_close_fd=-1;
    n->checkpoint_walk_retained_fd=-1;n->checkpoint_temp_failed_close_fd=-1;
    if(!checkpoint_workspace(n,o)){
        if(n->checkpoint_walk_uncertain){a->poisoned=true;return CHECKPOINT_UNCERTAIN;}
        return CHECKPOINT_HELD;
    }
    const vr_native_subtitle_lease *l=&a->owner->lease;
    char work[128],generation[32];int w=snprintf(work,sizeof(work),"v2/sub/%s/%s/work",l->task_id,l->job_id);
    int g=snprintf(generation,sizeof(generation),"%d",l->generation);
    int q=snprintf(n->checkpoint_name,sizeof(n->checkpoint_name),"asr-%05zu.json",o->checkpoint_index);
    if(w<0||(size_t)w>=sizeof(work)||g<0||(size_t)g>=sizeof(generation)||q<0||(size_t)q>=sizeof(n->checkpoint_name)||
       !o->checkpoint_workspace_key||strcmp(work,o->checkpoint_workspace_key)||
       strnlen(o->source_video_key,1025U)>1024U||!*o->source_video_key||
       !checkpoint_path_missing(o->checkpoint_workspace_fd,n->checkpoint_name))return CHECKPOINT_HELD;
    /* Original selective_lease before atomic_write; recheck the stronger
     * existing B198 exact lease, without retaining an idle transaction. */
    if(!connect_session(a,a->deadline,cancel))return CHECKPOINT_HELD;
    bool preflight=false;
    db_outcome checked=lease(a,sublimit(a->deadline,5000U),cancel,&preflight);
    if(checked!=DB_OK){a->poisoned=true;return CHECKPOINT_UNCERTAIN;}
    close_no_lock(a);if(!preflight)return CHECKPOINT_HELD;
    size_t bytes=0;char *body=checkpoint_encode(n,o,&bytes);
    if(!body||!bytes){free(body);return CHECKPOINT_HELD;}
    unsigned char hash[32],random[16];char token[33];
    if(!vr_crypto_sha256((const unsigned char*)body,bytes,hash)||!vr_crypto_random_bytes(random,sizeof(random))){free(body);return CHECKPOINT_HELD;}
    checkpoint_digest_hex(hash,sizeof(hash),n->checkpoint_body_sha256);checkpoint_digest_hex(random,sizeof(random),token);
    q=snprintf(n->checkpoint_temp,sizeof(n->checkpoint_temp),".checkpoint-%s.vr2-upload.partial",token);
    if(q<0||(size_t)q>=sizeof(n->checkpoint_temp)){free(body);return CHECKPOINT_HELD;}
    int dir=o->checkpoint_workspace_fd,fd=-1;struct stat inode={0};bool owned=false,transaction=false,renamed=false;
    if(!checkpoint_workspace(n,o)||!live(a->deadline,cancel)){
        if(n->checkpoint_walk_uncertain)goto unknown;
        free(body);return CHECKPOINT_HELD;
    }
    fd=openat(dir,n->checkpoint_temp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0){free(body);return CHECKPOINT_HELD;}
    if(fstat(fd,&inode)||!S_ISREG(inode.st_mode)||inode.st_nlink!=1||inode.st_size!=0||
       inode.st_uid!=geteuid()||(inode.st_mode&0777)!=0600)goto unknown;
    owned=true;n->checkpoint_dev=(uint64_t)inode.st_dev;n->checkpoint_ino=(uint64_t)inode.st_ino;
    size_t sent=0;
    while(sent<bytes){
        if(!live(a->deadline,cancel))goto unknown;
        ssize_t m=write(fd,body+sent,bytes-sent);
        if(m<0&&errno==EINTR)continue;
        if(m<=0||(size_t)m>bytes-sent)goto unknown;sent+=(size_t)m;
    }
    if(fsync(fd)||fstat(fd,&inode)||inode.st_nlink!=1||inode.st_size<0||(uint64_t)inode.st_size!=bytes||
       (uint64_t)inode.st_dev!=n->checkpoint_dev||(uint64_t)inode.st_ino!=n->checkpoint_ino)goto unknown;
    /* A failed close is never retried against a possibly reused descriptor. */
    {int closing=fd;fd=-1;if(close(closing)){n->checkpoint_temp_failed_close_fd=closing;goto unknown;}}
    free(body);body=NULL;
    if(!checkpoint_inode(n,o,n->checkpoint_temp,&inode)||!checkpoint_path_missing(dir,n->checkpoint_name))goto unknown;
    if(!live(a->deadline,cancel))goto cleanup;
    if(!connect_session(a,a->deadline,cancel))goto cleanup;
    if(!checkpoint_command(a,"BEGIN","BEGIN",PQTRANS_IDLE,PQTRANS_INTRANS,sublimit(a->deadline,5000U)))goto unknown;
    transaction=true;int z;
    z=checkpoint_row(a,"SELECT id::text FROM public.tasks WHERE id=$1::uuid AND runtime_owner='rust' AND status::text<>'canceled' AND stopped_status IS NULL FOR UPDATE",
        1,(const char *const[]){l->task_id},l->task_id,CHECKPOINT_ROW_UUID,sublimit(a->deadline,5000U));
    if(z<0)goto unknown;if(!z)goto rollback;
    z=checkpoint_row(a,"SELECT id::text FROM public.vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer AND current_stage='subtitle' AND state='running' FOR UPDATE",
        3,(const char *const[]){l->workflow_id,l->task_id,generation},l->workflow_id,CHECKPOINT_ROW_UUID,sublimit(a->deadline,5000U));
    if(z<0)goto unknown;if(!z)goto rollback;
    z=checkpoint_row(a,"SELECT id::text FROM public.vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND generation=$4::integer AND stage='subtitle' AND state='running' AND lease_token=$5::uuid FOR UPDATE",
        5,(const char *const[]){l->job_id,l->workflow_id,l->task_id,generation,l->lease_token},l->job_id,CHECKPOINT_ROW_UUID,sublimit(a->deadline,5000U));
    if(z<0)goto unknown;if(!z)goto rollback;
    /* Conservative source registration check; filesystem-derived digest,
     * resumed/legacy identity and existing checkpoint cases remain held. */
    z=checkpoint_row(a,"SELECT sha256 FROM public.assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind='video_raw'::public.asset_kind ORDER BY created_at DESC LIMIT 1",
        2,(const char *const[]){l->task_id,o->source_video_key},o->source_video_sha256,CHECKPOINT_ROW_DIGEST,sublimit(a->deadline,5000U));
    if(z<0)goto unknown;if(!z)goto rollback;
    z=checkpoint_row(a,"SELECT COALESCE(lease_until>clock_timestamp(),false)::text FROM public.vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){l->job_id},"true",CHECKPOINT_ROW_BOOL,sublimit(a->deadline,5000U));
    if(z<0)goto unknown;if(!z)goto rollback;
    if(!live(a->deadline,cancel))goto rollback;
    if(!checkpoint_inode(n,o,n->checkpoint_temp,&inode)||!checkpoint_path_missing(dir,n->checkpoint_name))goto unknown;
    /* Fresh-miss subset only: the original rename replacement of an
     * existing invalid/legacy checkpoint is not yet qualified. */
    if(renameat2(dir,n->checkpoint_temp,dir,n->checkpoint_name,RENAME_NOREPLACE))goto unknown;
    renamed=true;n->checkpoint_renamed=true;
    if(!checkpoint_inode(n,o,n->checkpoint_name,&inode)||!checkpoint_path_missing(dir,n->checkpoint_temp))goto unknown;
    if(!checkpoint_command(a,"COMMIT","COMMIT",PQTRANS_INTRANS,PQTRANS_IDLE,sublimit(a->deadline,5000U)))goto unknown;
    transaction=false;n->checkpoint_commit_ack=true;
    if(!checkpoint_inode(n,o,n->checkpoint_name,&inode)||!checkpoint_path_missing(dir,n->checkpoint_temp))goto unknown;
    /* Acknowledged durable install survives cancellation, but no cursor
     * or caller success is released without the final current owner proof. */
    bool final_live=live(a->deadline,cancel);
    close_no_lock(a);return final_live?CHECKPOINT_COMMITTED:CHECKPOINT_HELD;
rollback:
    if(!checkpoint_command(a,"ROLLBACK","ROLLBACK",PQTRANS_INTRANS,PQTRANS_IDLE,sublimit(a->deadline,5000U)))goto unknown;
    transaction=false;close_no_lock(a);
cleanup:
    if(!owned||renamed||transaction||!checkpoint_inode(n,o,n->checkpoint_temp,&inode)||
       unlinkat(dir,n->checkpoint_temp,0)||!checkpoint_path_missing(dir,n->checkpoint_temp))goto unknown;
    return CHECKPOINT_HELD;
unknown:
    free(body);n->checkpoint_retained_fd=fd; /* do not close or retry unknown ownership */
    a->poisoned=true;return CHECKPOINT_UNCERTAIN;
}
