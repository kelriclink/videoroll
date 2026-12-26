/* Included in youtube_sources.c because only this TU can mint the existing
 * opaque B130 scan continuation. No new resolver/transport, no public token. */
struct vr_v2_manual_scan_owner {
    vr_db_pool *db;const atomic_bool *cancel;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],decoded_id[64],source_uuid[37];
    int64_t configured_ttl;
    bool authenticated,private_db,private_namespaces,exclusive_db,ingress_owned,consumed,tainted;
    bool attempted,commit_ack,rollback_unconfirmed,read_close_uncertain,handed_off;
    char token[37],started[128],until[128],expected_hash[65];
};
static vr_v2_manual_scan_owner *manual_scan_registered=NULL;
static bool manual_scan_authority(const vr_v2_manual_scan_owner *a,vr_db_pool *db,const atomic_bool *cancel){
#if defined(VR_ENABLE_QUALIFIED_V2_MANUAL_SOURCE_SCAN) && VR_ENABLE_QUALIFIED_V2_MANUAL_SOURCE_SCAN == 1
    struct stat m,n;
    return subscription_enabled()&&a&&a==manual_scan_registered&&!a->tainted&&a->db==db&&cancel&&cancel==a->cancel&&!atomic_load(cancel)&&
        a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&a->authenticated&&a->private_db&&a->private_namespaces&&a->exclusive_db&&a->ingress_owned&&
        memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
        memchr(a->decoded_id,0,sizeof(a->decoded_id))&&memchr(a->source_uuid,0,sizeof(a->source_uuid))&&
        !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)cancel;(void)manual_scan_registered;return false;
#endif
}
static bool manual_scan_continuation(const vr_youtube_subscription_due *d,const atomic_bool *cancel){
    const vr_v2_manual_scan_owner *a=d->manual_owner;
    /* Old due-only behavior unchanged. Only a native manual handoff carries
     * this owner. Later B130/B136 callers cannot substitute cancel or DB. */
    return !a||(manual_scan_authority(a,d->database,cancel)&&a->consumed&&a->commit_ack&&a->handed_off&&
       d->manual_cancel==cancel&&!strcmp(d->uuid,a->source_uuid)&&!strcmp(d->token,a->token));
}
bool vr_v2_youtube_manual_scan_handoff_matches(const vr_youtube_subscription_due *d,const vr_v2_manual_scan_owner *owner,
    vr_db_pool *db,const atomic_bool *cancel,char source_uuid[37],int64_t *ttl){
    if(!d||!owner||!source_uuid||!ttl||d->manual_owner!=owner||d->database!=db||
       !manual_scan_continuation(d,cancel)||d->consumed)return false;
    memcpy(source_uuid,d->uuid,37U);*ttl=d->ttl;return true;
}
static int manual_scan_fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return status;
}
static bool manual_scan_uuid(const char *s,char out[37]){
    size_t n=s?strnlen(s,64U):0;if(!n||n==64U||(n==45U&&memcmp(s,"urn:uuid:",9)))return false;
    unsigned char id[16];static const char hex[]="0123456789abcdef";
    if(!vr_agent_uuid_parse(s,n,id))return false;
    size_t at=0;for(size_t i=0;i<16U;i++){if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';out[at++]=hex[id[i]>>4U];out[at++]=hex[id[i]&15U];}
    out[at]=0;return true;
}
static bool manual_scan_command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=source_tx_query(tx,sql,0,NULL,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;vr_db_result_free(r);return ok;
}
static bool manual_scan_truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=source_tx_query(tx,sql,n,p,&r,e);const char *v=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool manual_scan_identity(vr_db_transaction *tx,const vr_v2_manual_scan_owner *a,vr_error *e){
    return manual_scan_truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b240.synthetic.manual.source.scan' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,(const char *const[]){a->system_id,a->marker},e);
}
static bool manual_scan_current(vr_db_transaction *tx,const vr_v2_manual_scan_owner *a,const atomic_bool *c,vr_error *e){
    return manual_scan_authority(a,a->db,c)&&manual_scan_identity(tx,a,e)&&manual_scan_authority(a,a->db,c);
}
static bool manual_scan_begin(vr_db_pool *db,const vr_v2_manual_scan_owner *a,const atomic_bool *c,bool read,vr_db_transaction **tx,vr_error *e){
    return manual_scan_authority(a,db,c)&&vr_db_transaction_begin(db,tx,e)&&
        manual_scan_command(*tx,read?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",e)&&subscription_timeout(*tx,e)&&
        manual_scan_command(*tx,"SET LOCAL TIME ZONE 'UTC'",e)&&manual_scan_command(*tx,"SET LOCAL search_path=public,pg_catalog",e)&&manual_scan_current(*tx,a,c,e);
}
static bool manual_scan_copy(vr_db_result *r,size_t col,char *dst,size_t cap){
    size_t n=0;const char *s=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,col,&n):NULL;
    if(!s||!n||n>=cap||memchr(s,0,n))return false;memcpy(dst,s,n);dst[n]=0;return true;
}
static bool manual_scan_ack(vr_db_transaction **tx,vr_v2_manual_scan_owner *a,vr_error *e){
    if(!*tx)return true;vr_db_transaction *t=*tx;*tx=NULL;vr_error old={0};if(e)old=*e;
    if(vr_db_transaction_commit(t,e)){if(e)*e=old;return true;}
    a->tainted=true;if(a->commit_ack)a->read_close_uncertain=true;return false;
}
#define VR_MANUAL_SCAN_HASH(expr) "encode(sha256(convert_to((" expr ")::text,'UTF8')),'hex')"
static const char manual_scan_expected[]="SELECT (scan_lock_until IS NULL OR scan_lock_until<now()),now()::text,(now()+($3::bigint*interval '1 second'))::text,"
    VR_MANUAL_SCAN_HASH("to_jsonb(s)||jsonb_build_object('scan_lock_owner',$1::text,'scan_lock_until',now()+($3::bigint*interval '1 second'),'last_scan_started_at',now(),'last_scan_error',NULL,'updated_at',now())")
    " FROM youtube_sources s WHERE id=$2::uuid FOR UPDATE";
static bool manual_scan_proof(vr_db_transaction *tx,const vr_v2_manual_scan_owner *o,vr_error *e){
    return manual_scan_truth(tx,"SELECT EXISTS(SELECT 1 FROM youtube_sources s WHERE id=$1::uuid AND scan_lock_owner=$2"
        " AND last_scan_started_at=$3::timestamptz AND scan_lock_until=$4::timestamptz AND scan_lock_until>now() AND "
        VR_MANUAL_SCAN_HASH("to_jsonb(s)") "=$5)",5,(const char *const[]){o->source_uuid,o->token,o->started,o->until,o->expected_hash},e);
}
/* Rust check_source derives a canonical URL regardless of optional stored URL.
 * Only proven ASCII literal host subset reused here; no network, unqualified
 * reqwest WHATWG edge cases retain the already committed lease. */
static bool manual_scan_url(const char *url,vr_error *e){
    if(!url)return true;
    size_t n=strlen(url);if(n<9U||n>4096U||memcmp(url,"https://",8))return false;
    const char *p=url+8;size_t host=0,len=n-8;
    while(host<len&&p[host]!='/'&&p[host]!='?'&&p[host]!='#')++host;
    if(!((host==11U&&!memcmp(p,"youtube.com",11U))||(host==15U&&!memcmp(p,"www.youtube.com",15U))||(host==13U&&!memcmp(p,"m.youtube.com",13U))))return false;
    for(size_t i=host;i<len;i++){unsigned char c=(unsigned char)p[i];if(c<33U||c>126U||c=='%'||c==92U)return false;}
    return subscription_url(url,e);
}
int vr_v2_youtube_manual_scan_claim_draft(vr_db_pool *db,const vr_v2_manual_scan_owner *a,
    const char *raw,const atomic_bool *cancel,vr_v2_manual_scan_outcome *out,
    vr_youtube_subscription_due **continuation,vr_error *e){
    if(!out||*out!=VR_V2_SCAN_NO_ACK||!continuation||*continuation||!e||!manual_scan_authority(a,db,cancel)||a->consumed||
       !raw||strnlen(raw,sizeof(a->decoded_id))==sizeof(a->decoded_id)||strcmp(raw,a->decoded_id))
        return manual_scan_fail(e,503,"YouTube manual scan owner not qualified");
    vr_v2_manual_scan_owner *o=manual_scan_registered;o->consumed=true;char id[37];
    if(!manual_scan_uuid(o->decoded_id,id))return manual_scan_fail(e,400,"invalid YouTube source identifier");
    if(strcmp(id,o->source_uuid))return manual_scan_fail(e,503,"YouTube manual scan identifier not owned");
    int64_t ttl=o->configured_ttl<60?60:o->configured_ttl;
    if(ttl>3600)return manual_scan_fail(e,503,"YouTube source scan TTL outside qualified bounds");
    char ttl_text[24];int t=snprintf(ttl_text,sizeof(ttl_text),"%lld",(long long)ttl);
    if(t<=0||(size_t)t>=sizeof(ttl_text))return manual_scan_fail(e,503,"YouTube source scan TTL unavailable");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_youtube_subscription_due *d=NULL;int status=503;
    if(!manual_scan_authority(a,db,cancel)||!make_uuid(o->token,e)||!subscription_uuid(o->token)||
       !manual_scan_begin(db,o,cancel,false,&tx,e))goto done;
    const char *claim[]={o->token,o->source_uuid,ttl_text};
    if(!source_tx_query(tx,manual_scan_expected,3,claim,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=manual_scan_fail(e,409,"source is missing or already being scanned");goto no_write;}
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *eligible=vr_db_result_value(r,0,0,NULL);if(!eligible)goto done;
    if(!strcmp(eligible,"f")){status=manual_scan_fail(e,409,"source is missing or already being scanned");goto no_write;}
    if(strcmp(eligible,"t")||!manual_scan_copy(r,1,o->started,sizeof(o->started))||
       !manual_scan_copy(r,2,o->until,sizeof(o->until))||!manual_scan_copy(r,3,o->expected_hash,sizeof(o->expected_hash))||
       !manual_scan_current(tx,o,cancel,e))goto done;
    vr_db_result_free(r);r=NULL;
    /* Original Rust force=true excludes due/enabled/global pause checks. */
    o->attempted=true;
    if(!source_tx_query(tx,VR_YOUTUBE_FORCE_CLAIM_SQL "last_scan_started_at::text",3,claim,&r,e))goto done;
    char start[128];if(!manual_scan_copy(r,0,start,sizeof(start))||strcmp(start,o->started)||
       !manual_scan_proof(tx,o,e)||!manual_scan_current(tx,o,cancel,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!manual_scan_ack(&tx,o,e))goto done;
    o->commit_ack=true;*out=VR_V2_SCAN_COMMITTED_HELD;
    /* Rust commits the claim before metadata lookup/validation. A failure now
     * must retain the exact token/expiry and never clear/retry the lease. */
    if(!manual_scan_begin(db,o,cancel,true,&tx,e)||
       !source_tx_query(tx,"SELECT CASE WHEN octet_length(source_url)<=4096 THEN source_url END,source_type::text,"
        "CASE WHEN octet_length(source_id)<=128 THEN source_id END,license::text,CASE WHEN octet_length(proof_url)<=2048 THEN proof_url END,scan_limit::text,auto_process,"
        "COALESCE(octet_length(source_url)>4096,false) OR COALESCE(octet_length(proof_url)>2048,false),"
        "pg_typeof(scan_limit)='integer'::regtype AND pg_typeof(auto_process)='boolean'::regtype "
        "FROM youtube_sources WHERE id=$1::uuid AND scan_lock_owner=$2 AND scan_lock_until>now()",2,(const char *const[]){o->source_uuid,o->token},&r,e))goto done;
    if(!vr_db_result_rows(r)){status=manual_scan_fail(e,409,"YouTube source scan claim expired");goto committed_error;}
    if(vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=9U)goto done;
    const char *url=vr_db_result_value(r,0,0,NULL),*type=vr_db_result_value(r,0,1,NULL),*source=vr_db_result_value(r,0,2,NULL),
       *license=vr_db_result_value(r,0,3,NULL),*limit=vr_db_result_value(r,0,5,NULL),*automatic=vr_db_result_value(r,0,6,NULL),
       *over=vr_db_result_value(r,0,7,NULL),*typed=vr_db_result_value(r,0,8,NULL);
    if(!type||!source||!typed||strcmp(typed,"t")||!over||strcmp(over,"f")||!limit||!automatic||(strcmp(automatic,"t")&&strcmp(automatic,"f")))goto done;
    if(strcmp(type,"channel")&&strcmp(type,"playlist")){status=manual_scan_fail(e,400,"YouTube source type must be channel or playlist");goto committed_error;}
    if(!source_scan_id_valid(type,source,strlen(source))){status=manual_scan_fail(e,400,"YouTube source ID malformed");goto committed_error;}
    if(!manual_scan_url(url,e)||!subscription_license(license))goto done;
    errno=0;char *end=NULL;long n=strtol(limit,&end,10);if(errno||!end||end==limit||*end||n<INT32_MIN||n>INT32_MAX)goto done;
    if(n<1)n=1;if(n>200)n=200;
    d=calloc(1,sizeof(*d));if(!d)goto done;
    d->database=db;d->manual_owner=o;d->manual_cancel=cancel;d->ttl=ttl;d->phase=VR_SUB_PRIMARY;d->limit=(size_t)n;d->auto_process=!strcmp(automatic,"t");
    memcpy(d->uuid,o->source_uuid,37U);memcpy(d->token,o->token,37U);
    (void)snprintf(d->type,sizeof(d->type),"%s",type);(void)snprintf(d->id,sizeof(d->id),"%s",source);
    (void)snprintf(d->license,sizeof(d->license),"%s",license);
    if(!copy_result_text(r,0,4,&d->proof,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!manual_scan_proof(tx,o,e)||!manual_scan_current(tx,o,cancel,e)||!manual_scan_ack(&tx,o,e)||!manual_scan_authority(o,db,cancel))goto done;
    o->handed_off=true;*continuation=d;*out=VR_V2_SCAN_CONTINUATION_READY;
    return 200; /* internal continuation, not HTTP response/report */
no_write:
    vr_db_result_free(r);r=NULL;
    if(manual_scan_current(tx,o,cancel,e)&&manual_scan_ack(&tx,o,e)&&manual_scan_authority(o,db,cancel))return status;
    status=503;goto done;
committed_error:
    vr_db_result_free(r);r=NULL;
    if(manual_scan_current(tx,o,cancel,e)&&manual_scan_ack(&tx,o,e)&&manual_scan_authority(o,db,cancel)){
        o->tainted=true;return status;
    }
done:
    vr_db_result_free(r);vr_youtube_subscription_free(d);
    if(o->attempted&&!o->commit_ack){o->tainted=true;o->rollback_unconfirmed=tx!=NULL;*out=VR_V2_SCAN_CLAIM_UNKNOWN;}
    if(o->commit_ack){o->tainted=true;if(tx)o->read_close_uncertain=true;}
    if(tx){o->tainted=true;vr_db_transaction_rollback(tx);}
    return manual_scan_fail(e,503,"YouTube manual scan lease or owner not qualified; no retry");
}
#undef VR_MANUAL_SCAN_HASH
