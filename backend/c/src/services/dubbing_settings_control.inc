/* B208 three original typed YouDub settings PUT source handlers.
 * No route registration or authority issuer. */
typedef struct {bool auto_batch,idle_set;uint64_t size,idle;enum {SETTING_VOX,SETTING_MOSS,SETTING_INVALID} provider;} yd_setting_request;
static bool setting_mime_token(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        (c&&strchr("!#$%&'*+-.^_`|~",(int)c)!=NULL);
}
/* Ordinary Axum JSON MIME family and bounded conventional parameters;
 * unusual syntax held, no caller boolean. */
static bool setting_json_mime(const char *value,size_t len){
    if(!value||len<=12U||len>4096U||memchr(value,0,len)||strncasecmp(value,"application/",12U))return false;
    const char *p=value+12U,*end=value+len,*start=p,*plus=NULL;
    while(p<end&&*p!=';'){
        if(!setting_mime_token((unsigned char)*p))return false;
        if(*p=='+'&&p>start)plus=p;++p;
    }
    if(p==start||!(((size_t)(p-start)==4U&&!strncasecmp(start,"json",4U))||
       (plus&&p-plus==5&&!strncasecmp(plus+1,"json",4U))))return false;
    while(p<end){
        if(*p++!=';')return false;while(p<end&&*p==' ')++p;
        const char *key=p;while(p<end&&setting_mime_token((unsigned char)*p))++p;
        if(p==key||p==end||*p++!='=')return false;
        if(p<end&&*p=='"'){
            ++p;while(p<end&&*p!='"'){unsigned char c=(unsigned char)*p++;if(c<32U||c>=127U||c=='\\')return false;}
            if(p==end||*p++!='"')return false;
        }else{
            const char *v=p;while(p<end&&setting_mime_token((unsigned char)*p))++p;
            if(p==v)return false;
        }
        while(p<end&&*p==' ')++p;
        if(p<end&&*p!=';')return false;
    }
    return true;
}
static unsigned parse_setting(vr_dubbing_setting_operation op,const char *data,size_t n,yd_setting_request *out){
    memset(out,0,sizeof(*out));out->provider=SETTING_INVALID;
    if(n>ENGINE_BODY_CAP)return 413U;if(!depth_ok(data,n))return 400U;
    yyjson_doc *d=yyjson_read(data,n,0);if(!d)return 400U;
    yyjson_val *root=yyjson_doc_get_root(d);yyjson_obj_iter it;bool ok=yyjson_obj_iter_init(root,&it);
    const char *names[3]={0};unsigned required=0,count=0,seen=0;
    switch(op){
        case VR_DUBBING_SETTING_PROVIDER:names[0]="provider";required=1U;count=1U;break;
        case VR_DUBBING_SETTING_BATCH:names[0]="tts_auto_batch";names[1]="tts_batch_size";required=3U;count=2U;break;
        case VR_DUBBING_SETTING_MOSS_BATCH:names[0]="moss_auto_batch";names[1]="moss_batch_size";names[2]="moss_idle_seconds";required=3U;count=3U;break;
        default:yyjson_doc_free(d);return 501U;
    }
    yyjson_val *key;
    while(ok&&(key=yyjson_obj_iter_next(&it))!=NULL){
        unsigned i=0;for(;i<count;++i)if(yyjson_get_len(key)==strlen(names[i])&&!memcmp(yyjson_get_str(key),names[i],yyjson_get_len(key)))break;
        if(i==count)continue;
        if(seen&(1U<<i)){ok=false;break;}seen|=1U<<i;
        yyjson_val *v=yyjson_obj_iter_get_val(key);
        if(op==VR_DUBBING_SETTING_PROVIDER){
            if(!yyjson_is_str(v)){ok=false;break;}
            if(yyjson_equals_str(v,"voxcpm2"))out->provider=SETTING_VOX;
            else if(yyjson_equals_str(v,"moss-tts"))out->provider=SETTING_MOSS;
        }else if(i==0U){
            if(!yyjson_is_bool(v)){ok=false;break;}out->auto_batch=yyjson_get_bool(v);
        }else if(i==1U){
            if(!yyjson_is_uint(v)||yyjson_get_uint(v)>SIZE_MAX){ok=false;break;}out->size=yyjson_get_uint(v);
        }else if(!yyjson_is_null(v)){
            if(!yyjson_is_uint(v)){ok=false;break;}out->idle_set=true;out->idle=yyjson_get_uint(v);
        }
    }
    yyjson_doc_free(d);return ok&&(seen&required)==required?200U:422U;
}
static unsigned setting_plain(char **response,bool *plain,unsigned status){
    *plain=true;const char *text=status==415U?"Expected request with `Content-Type: application/json`":
        status==413U?"Failed to buffer the request body: length limit exceeded":
        status==400U?"Failed to parse the request body as JSON":"Failed to deserialize the JSON body into the target type";
    *response=strdup(text);return *response?status:500U;
}
struct vr_dubbing_settings_authority {
    int runtime_fd;const char *runtime;uid_t uid;gid_t gid;
    const vr_config *config;vr_db_pool *database;
    vr_dubbing_setting_operation operation;size_t body_length,mime_length;
    unsigned char body_sha[32],mime_sha[32],typed_sha[32];
    atomic_flag consumed;yd_settings_attempt attempt;
};
#undef VR_YD_SETTINGS_SOURCE
#if defined(VR_WITH_YD_SETTINGS_CONTROL_DRAFT) && VR_WITH_YD_SETTINGS_CONTROL_DRAFT == 1
#define VR_YD_SETTINGS_SOURCE 1
/* Private original operation/runtime owner; no constructor or issuer. */
static vr_dubbing_settings_authority setting_authority_marker={.runtime_fd=-1,.consumed=ATOMIC_FLAG_INIT};
static bool setting_scope(const vr_dubbing_settings_authority *a,const char *runtime,int dir){
    struct stat first,second;
    return a==&setting_authority_marker&&a->runtime_fd>=0&&a->uid==geteuid()&&a->gid==getegid()&&a->runtime&&runtime&&
        !strcmp(a->runtime,runtime)&&fstat(a->runtime_fd,&first)==0&&fstat(dir,&second)==0&&
        secure_meta(&first,true)&&secure_meta(&second,true)&&first.st_dev==second.st_dev&&first.st_ino==second.st_ino&&same_runtime(runtime,dir);
}
static bool setting_paths(const vr_config *config,const char *runtime,yd_paths *p,char py[PATH_MAX],char vox[PATH_MAX]){
    p->runtime=runtime;
    p->python=config->youdub_python?config->youdub_python:getenv("VIDEOROLL_YOUDUB_PYTHON");
    if(!p->python){if(!yd_path(py,runtime,"venv/bin/python"))return false;p->python=py;}
    p->bridge=config->youdub_bridge?config->youdub_bridge:getenv("VIDEOROLL_V2_YOUDUB_BRIDGE");
    p->vox=getenv("VOXCPM_MODEL_DIR");
    if(!p->vox){if(!yd_path(vox,runtime,"models/OpenBMB__VoxCPM2-modelscope"))return false;p->vox=vox;}
    p->moss=getenv("MOSS_TTS_MODEL_DIR");if(!p->moss)p->moss="/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5";
    p->codec=getenv("MOSS_TTS_CODEC_DIR");if(!p->codec)p->codec="/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer";
    return true; /* bridge is producer proof, not original model readiness */
}
static yd_persist setting_write(int dir,const char *runtime,int lock,const yd_control *old,
    vr_dubbing_setting_operation operation,const yd_setting_request *r,const atomic_bool *cancel,yd_settings_attempt *attempt){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return YD_UNWRITTEN;
    yyjson_val *original=yyjson_doc_get_root(old->value);
    yyjson_mut_val *root=yyjson_is_obj(original)?yyjson_val_mut_copy(d,original):yyjson_mut_obj(d);
    bool ok=root!=NULL;yd_persist result=YD_UNWRITTEN;
    if(ok&&operation==VR_DUBBING_SETTING_PROVIDER)
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_provider"),yyjson_mut_str(d,r->provider==SETTING_MOSS?"moss-tts":"voxcpm2"));
    else if(ok&&operation==VR_DUBBING_SETTING_BATCH)
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_auto_batch"),yyjson_mut_bool(d,r->auto_batch))&&
           yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_batch_size"),yyjson_mut_uint(d,r->size));
    else if(ok&&operation==VR_DUBBING_SETTING_MOSS_BATCH){
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_auto_batch"),yyjson_mut_bool(d,r->auto_batch))&&
           yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_batch_size"),yyjson_mut_uint(d,r->size));
        if(ok&&r->idle_set)ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_idle_seconds"),yyjson_mut_uint(d,r->idle));
    }else ok=false;
    if(ok){yyjson_mut_doc_set_root(d,root);result=yd_persist_doc(dir,old,d,runtime,lock,cancel,attempt);}
    yyjson_mut_doc_free(d);return result;
}
static bool setting_request_bound(const vr_dubbing_settings_authority *a,const vr_config *config,vr_db_pool *db,
    vr_dubbing_setting_operation operation,const yd_setting_request *r,const char *data,size_t length,const char *mime,size_t mime_len){
    if(a!=&setting_authority_marker||!config||!db||!r||a->config!=config||a->database!=db||a->operation!=operation||
       !data||!mime||length!=a->body_length||mime_len!=a->mime_length)return false;
    /* Explicit bytes, no struct padding/ABI: operation, parsed provider,
     * bool flags and two little-endian uint64 values. Bind parsed values
     * too so a changed raw buffer cannot authorize a different parsed op. */
    unsigned char typed[20]={(unsigned char)operation,(unsigned char)r->provider,r->auto_batch?1U:0U,r->idle_set?1U:0U};
    for(unsigned i=0;i<8U;++i){
        typed[4U+i]=(unsigned char)(r->size>>(8U*i));typed[12U+i]=(unsigned char)(r->idle>>(8U*i));
    }
    unsigned char body_sha[32],mime_sha[32],typed_sha[32];
    bool ok=setting_json_mime(mime,mime_len)&&vr_crypto_sha256((const unsigned char*)data,length,body_sha)&&
        vr_crypto_sha256((const unsigned char*)mime,mime_len,mime_sha)&&vr_crypto_sha256(typed,sizeof(typed),typed_sha)&&
        vr_crypto_constant_time_equal(body_sha,a->body_sha,32U)&&vr_crypto_constant_time_equal(mime_sha,a->mime_sha,32U)&&
        vr_crypto_constant_time_equal(typed_sha,a->typed_sha,32U);
    vr_crypto_clear(body_sha,32U);vr_crypto_clear(mime_sha,32U);vr_crypto_clear(typed_sha,32U);return ok;
}
static unsigned setting_run(const vr_config *config,vr_db_pool *db,vr_dubbing_setting_operation operation,
    const yd_setting_request *r,const vr_dubbing_settings_authority *authority,const char *data,size_t length,
    const char *mime,size_t mime_len,const atomic_bool *cancel,char **response){
    /* Exact config/DB + original raw body and MIME binding, before
     * environment, file, DB, status or process access. No caller digest. */
    if(!setting_request_bound(authority,config,db,operation,r,data,length,mime,mime_len)||
       authority->runtime_fd<0||!authority->runtime||authority->uid!=geteuid()||authority->gid!=getegid()||
       !cancel||atomic_load(cancel))
        return reply(response,501U,"C YouDub settings authority is not qualified");
    if(atomic_flag_test_and_set(&setting_authority_marker.consumed))
        return reply(response,501U,"C YouDub settings authority already consumed");
    yd_settings_attempt *attempt=&setting_authority_marker.attempt;
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if(backend&&!strcmp(backend,"index-echo"))return reply(response,400U,
        operation==VR_DUBBING_SETTING_PROVIDER?"invalid input: YouDub TTS provider selection is unavailable while Index-Echo is selected":
        operation==VR_DUBBING_SETTING_BATCH?"invalid input: batch settings require VoxCPM2":"invalid input: MOSS batch settings require the YouDub backend");
    if(operation==VR_DUBBING_SETTING_PROVIDER&&r->provider==SETTING_INVALID)
        return reply(response,400U,"invalid input: provider must be voxcpm2 or moss-tts");
    const char *runtime=config->youdub_runtime?config->youdub_runtime:getenv("VIDEOROLL_YOUDUB_RUNTIME");
    if(!runtime)runtime="/DATA/youdub-runtime";
    int dir=fcntl(authority->runtime_fd,F_DUPFD_CLOEXEC,3),lock=-1;
    unsigned status=500U;const char *detail="internal server error";yd_control old={0};
    const yd_operator *op=NULL;bool entered=false;yd_paths p={0};char py[PATH_MAX],vox[PATH_MAX];
    if(dir<0||!setting_scope(authority,runtime,dir)||cancelled(cancel)){
        status=501U;detail="C YouDub settings runtime is not qualified";goto done;
    }
    lock=yd_lock(dir,YD_LOCK,cancel);
    if(lock<0){status=409U;detail="conflict: YouDub control lock busy or unqualified";goto done;}
    if(!yd_load(dir,&old))goto done;
    if(operation==VR_DUBBING_SETTING_PROVIDER){
        yyjson_val *root=yyjson_doc_get_root(old.value),*value=yyjson_obj_get(root,"tts_provider");
        const char *requested=r->provider==SETTING_MOSS?"moss-tts":"voxcpm2";
        bool same=yyjson_is_str(value)?yyjson_equals_str(value,requested):r->provider==SETTING_VOX;
        /* Original same-provider no-op after lock, before readiness/busy. */
        if(same){status=200U;goto done;}
        if(!setting_paths(config,runtime,&p,py,vox)||!yd_ready(&p,r->provider==SETTING_MOSS?YD_MOSS:YD_VOX)){
            status=409U;detail=r->provider==SETTING_MOSS?"conflict: moss-tts model/runtime is not installed":"conflict: voxcpm2 model/runtime is not installed";goto done;
        }
        /* B102 producer fence needed across busy check and commit;
         * existing complete operator is still absent, no fake proof. */
        op=qualified_youdub_operator();
        if(!p.bridge||!trusted_entry(p.bridge,false,false)||!op||!op->enter||!op->leave||cancelled(cancel)){
            status=501U;detail="C YouDub provider producer fence not qualified";goto done;
        }
        attempt->producer_enter_attempted=true;
        if(!op->enter(dir,&p,cancel)){
            attempt->producer_release_uncertain=true;status=501U;detail="C YouDub provider producer fence not confirmed";goto done;
        }
        entered=true;attempt->producer_entered=true;status=yd_busy(db,true,cancel);
        if(status!=200U){
            detail=status==409U?"conflict: queued/running dubbing jobs must finish before switching TTS provider":"internal server error";goto done;
        }
        /* Original resident branch stop -> persist new -> start, with
         * exact rollback old provider on definite failures. B203 stop
         * only yields residue hold and launch/cleanup missing; never stop
         * or write when resident switch cannot be safely compensated. */
        if(yyjson_is_true(yyjson_obj_get(root,"enabled"))&&yyjson_is_true(yyjson_obj_get(root,"resident"))){
            status=501U;detail="C YouDub resident provider switch not qualified";goto done;
        }
    }
    if(cancelled(cancel)||!setting_scope(authority,runtime,dir)||!yd_named_lock(dir,lock,YD_LOCK)||!yd_control_same(dir,&old)){
        status=501U;detail="C YouDub settings ownership changed";goto done;
    }
    yd_persist saved=setting_write(dir,runtime,lock,&old,operation,r,cancel,attempt);
    if(saved!=YD_PERSISTED){
        status=saved==YD_COMMIT_UNCERTAIN?501U:500U;
        detail=saved==YD_COMMIT_UNCERTAIN?"C YouDub settings commit uncertain":"internal server error";goto done;
    }
    status=200U;
done:
    yyjson_doc_free(old.value);
    if(entered){
        attempt->producer_leave_attempted=true;op->leave();
        /* B102 void release cannot establish confirmed owner release.
         * Do not issue success even after confirmed durable provider commit. */
        attempt->producer_release_uncertain=true;status=501U;detail="C YouDub provider producer release not confirmed";
    }
    if(lock>=0&&close(lock)!=0){
        attempt->lock_close_uncertain=true;status=501U;detail="C YouDub control lock close uncertain";
    }
    if(dir>=0&&close(dir)!=0){
        attempt->runtime_close_uncertain=true;status=501U;detail="C YouDub runtime handle close uncertain";
    }
    /* Commit evidence remains private even if late cancellation, release,
     * close, or subsequent NativeStatus read fails. No rollback or retry. */
    if(attempt->commit_confirmed&&cancelled(cancel))attempt->cancel_after_commit=true;
    if(status==200U&&cancelled(cancel))return reply(response,503U,"service temporarily unavailable");
    if(status!=200U)return reply(response,status,detail);
    attempt->status_attempted=true;
    unsigned final=vr_dubbing_status(config,db,false,cancel,response);
    if(final!=200U||!*response)attempt->status_failed=true;
    if(cancelled(cancel)){
        if(attempt->commit_confirmed)attempt->cancel_after_commit=true;
        attempt->status_failed=true;free(*response);*response=NULL;
        return reply(response,503U,"service temporarily unavailable");
    }
    if(!*response)return reply(response,500U,"internal server error");
    return final;
}
#endif
unsigned int vr_dubbing_settings_control_draft(const vr_config *config,vr_db_pool *db,vr_dubbing_setting_operation operation,
    const vr_dubbing_settings_authority *authority,const char *content_type,size_t content_type_len,const char *data,size_t n,
    const atomic_bool *cancel,char **response,bool *plain_error){
    if(!response||*response||!plain_error)return 500U;*plain_error=false;
    if(operation!=VR_DUBBING_SETTING_PROVIDER&&operation!=VR_DUBBING_SETTING_BATCH&&operation!=VR_DUBBING_SETTING_MOSS_BATCH)
        return reply(response,501U,"C YouDub settings operation not qualified");
    if(!setting_json_mime(content_type,content_type_len))return setting_plain(response,plain_error,415U);
    yd_setting_request req;unsigned status=parse_setting(operation,data,n,&req);
    if(status!=200U)return setting_plain(response,plain_error,status);
    /* Rust batch semantic ranges precede the backend selector. */
    if(operation==VR_DUBBING_SETTING_BATCH&&(req.size<1U||req.size>32U))
        return reply(response,400U,"invalid input: VoxCPM2 batch size must be 1–32");
    if(operation==VR_DUBBING_SETTING_MOSS_BATCH){
        if(req.size<1U||req.size>32U)return reply(response,400U,"invalid input: MOSS batch size must be 1–32");
        if(req.idle_set&&(req.idle<15U||req.idle>600U))return reply(response,400U,"invalid input: MOSS idle timeout must be 15–600 seconds");
    }
#if defined(VR_YD_SETTINGS_SOURCE)
    return setting_run(config,db,operation,&req,authority,data,n,content_type,content_type_len,cancel,response);
#else
    (void)config;(void)db;(void)authority;(void)cancel;
    return reply(response,501U,"C YouDub settings control is not enabled");
#endif
}
