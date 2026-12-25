#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_p2_recovery_draft.h"
#include "videoroll/bili_p2_admission.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#define BODY_MAX 65536U
#define KEY_MAX 1024U
/* Only bounded row digests leave SQL, no configuration, raw receipt or
 * secret. KEEP preserves every physical field not explicitly in either
 * resolution/recovery UPDATE; attempt/claimed/finished separately checked. */
#define FULL "encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex')"
#define KEEP "encode(sha256(convert_to((to_jsonb(i)-ARRAY['p2_state','p2_attempt','p2_operator_evidence','p2_last_error','p2_claimed_at','p2_finished_at','updated_at']::text[])::text,'UTF8')),'hex')"
struct vr_bili_p2_recovery_ticket {
    vr_db_pool *db;const vr_bili_p2_recovery_operator *op;
    char marker[37],task[37],publish[37];int64_t p1,p2;
    unsigned char body_sha[32];size_t body_length;
    bool cli;atomic_bool consumed;
    /* No constructor or registry issuer. Future registry must prevent
     * reminting this exact operation after ambiguous outcome until explicit
     * independent reconciliation, not just reset this atomic. */
};
typedef struct {vr_db_pool *db;const char *marker;const vr_bili_p2_recovery_operator *op;const atomic_bool *cancel;vr_bili_p2_recovery_ticket *ticket;} scope;
typedef struct {
    char publish[37],task[37],dub[37],key[KEY_MAX+1U],state[16],filename[1025],row_sha[65],keep_sha[65],updated[96],claimed[96],finished[96];
    int64_t aid,cid;int32_t attempt;bool historical;
} record;
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_P2_RECOVERY_DRAFT) && VR_ENABLE_QUALIFIED_BILI_P2_RECOVERY_DRAFT == 1
    return false; /* independent actual operator registry issuer absent */
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){if(!s||strlen(s)!=36U)return false;for(size_t i=0;i<36U;i++){char c=s[i];if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}return true;}
static bool distinct(const char *a,const char *b){char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));}
static bool consume(const scope *s,bool cli,const char *task,const char *publish,const char *body,size_t n,int64_t p1,int64_t p2){
    vr_bili_p2_recovery_ticket *t=s->ticket;
    if(!authority()||!t||!s->db||!s->op||!active(s->cancel)||!uuid(s->marker)||!uuid(publish)||
       !memchr(t->marker,0,sizeof(t->marker))||!memchr(t->task,0,sizeof(t->task))||!memchr(t->publish,0,sizeof(t->publish))||
       t->db!=s->db||t->op!=s->op||strcmp(t->marker,s->marker)||strcmp(t->publish,publish)||t->cli!=cli)return false;
    if(cli){if(*t->task||task||body||n||t->body_length||p1<=0||p2<=0||p1==p2||t->p1!=p1||t->p2!=p2)return false;}
    else {
        if(!uuid(task)||strcmp(t->task,task)||!body||!n||n>BODY_MAX||t->body_length!=n||t->p1||t->p2||p1||p2)return false;
        unsigned char hash[32];bool match=vr_crypto_sha256((const unsigned char*)body,n,hash)&&vr_crypto_constant_time_equal(hash,t->body_sha,sizeof(hash));
        vr_crypto_clear(hash,sizeof(hash));if(!match)return false;
    }
    return !atomic_exchange(&t->consumed,true);
}
static bool own(const scope *s,vr_error *e){return authority()&&s->ticket&&atomic_load(&s->ticket->consumed)&&s->ticket->db==s->db&&s->ticket->op==s->op&&
    s->db&&active(s->cancel)&&uuid(s->marker)&&memchr(s->ticket->marker,0,sizeof(s->ticket->marker))&&!strcmp(s->marker,s->ticket->marker)&&s->op&&s->op->current_actor&&
    distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&s->op->current_actor(s->op->context,s->db,s->marker,e);}
static bool copy(char *d,size_t cap,const char *s){if(!s||!*s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1U);return true;}
static bool digest(const char *s){if(!s||strlen(s)!=64U)return false;for(size_t i=0;i<64U;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool positive(const char *s,int64_t *out){if(!s||!*s)return false;errno=0;char *end=NULL;long long n=strtoll(s,&end,10);if(errno||!end||*end||n<=0)return false;*out=(int64_t)n;return true;}
static bool bvid(const char *s){return s&&s[0]=='B'&&s[1]=='V'&&strlen(s)<=32U;}
static const char *v(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
static bool q(const scope *s,vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return own(s,e)&&vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool read_owned(const scope *s,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return own(s,e)&&vr_db_query_params(s->db,sql,n,args,r,e);
}
static bool begin(const scope *s,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return own(s,e)&&vr_db_transaction_begin(s->db,tx,e)&&q(s,*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);
}
static bool commit(const scope *s,vr_db_transaction **tx,vr_error *e){
    if(!own(s,e))return false;vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);
}
static bool one(vr_db_result *r){unsigned long n=0;return vr_db_result_affected_rows(r,&n)&&n==1;}
static bool flag(vr_db_result *r){return vr_db_result_rows(r)==1&&v(r,0)&&!strcmp(v(r,0),"t");}
static bool evidence_text(const char *text,size_t n,bool strict_count){
    if(!text||n>16384U||memchr(text,0,n))return false;
    size_t count=0,first=0,last=0;bool nonspace=false;
    for(int32_t i=0;i<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t*)text,i,(int32_t)n,cp);if(cp<0)return false;
        count++;if(!u_isUWhiteSpace(cp)){if(!nonspace)first=count;last=count;nonspace=true;}
    }
    return nonspace&&(!strict_count||(count<=4096U&&last-first+1U>=20U));
}
static bool parse_body(const char *json,size_t n,bool *published,char **evidence){
    if(!json||!n||n>BODY_MAX||!published||!evidence)return false;
    yyjson_doc *doc=yyjson_read(json,n,0);yyjson_val *r=doc?yyjson_doc_get_root(doc):NULL,*k,*val;
    bool ok=false,seen_p=false,seen_e=false;size_t idx=0,max=0;
    if(!yyjson_is_obj(r)||yyjson_obj_size(r)!=2)goto out;
    yyjson_obj_foreach(r,idx,max,k,val){
        const char *name=yyjson_get_str(k);size_t m=yyjson_get_len(k);
        if(m==9U&&!memcmp(name,"published",9U)&&!seen_p&&yyjson_is_bool(val)){*published=yyjson_get_bool(val);seen_p=true;}
        else if(m==8U&&!memcmp(name,"evidence",8U)&&!seen_e&&yyjson_is_str(val)){
            const char *s=yyjson_get_str(val);size_t len=yyjson_get_len(val);
            if(!s||len>BODY_MAX||memchr(s,0,len))goto out;*evidence=strndup(s,len);if(!*evidence)goto out;seen_e=true;
        }else goto out;
    }ok=seen_p&&seen_e;
out:yyjson_doc_free(doc);if(!ok){free(*evidence);*evidence=NULL;}return ok;
}
static vr_bili_p2_recovery_view view(record *r){return (vr_bili_p2_recovery_view){r->publish,r->task,r->dub,r->key,*r->filename?r->filename:NULL,r->row_sha,r->aid,r->cid,r->attempt,r->historical};}
static bool captured(vr_db_result *r,record *p){
    int64_t attempt=0;
    if(vr_db_result_rows(r)!=1||!uuid(v(r,0))||!uuid(v(r,1))||!uuid(v(r,2))||!copy(p->publish,sizeof(p->publish),v(r,0))||
        !copy(p->task,sizeof(p->task),v(r,1))||!copy(p->dub,sizeof(p->dub),v(r,2))||!positive(v(r,3),&p->aid)||!copy(p->key,sizeof(p->key),v(r,4))||
        !copy(p->state,sizeof(p->state),v(r,5))||!positive(v(r,6),&attempt)||attempt>32||!v(r,9)||!copy(p->updated,sizeof(p->updated),v(r,10))||
        !digest(v(r,13))||!copy(p->row_sha,sizeof(p->row_sha),v(r,13))||!digest(v(r,14))||!copy(p->keep_sha,sizeof(p->keep_sha),v(r,14))||!v(r,15)||strcmp(v(r,15),"t"))return false;
    p->attempt=(int32_t)attempt;p->historical=!strcmp(v(r,9),"rust-historical-p2-append");if(!p->historical&&strcmp(v(r,9),"rust-v2"))return false;
    if(v(r,7)&&!copy(p->filename,sizeof(p->filename),v(r,7)))return false;
    if(v(r,8)&&!positive(v(r,8),&p->cid))return false;
    if(v(r,11)&&!copy(p->claimed,sizeof(p->claimed),v(r,11)))return false;
    if(v(r,12)&&!copy(p->finished,sizeof(p->finished),v(r,12)))return false;
    return true;
}
static int load(const scope *s,const char *task,const char *publish,record *p,vr_error *e){
    vr_db_result *r=NULL;int result=-1;
    if(!read_owned(s,"SELECT i.id::text,i.task_id::text,i.p2_dubbing_job_id::text,i.p2_aid::text,"
        " CASE WHEN octet_length(i.p2_output_video_key)<=1024 THEN i.p2_output_video_key END,i.p2_state,i.p2_attempt::text,"
        " CASE WHEN octet_length(i.p2_uploaded_filename)<=1024 THEN i.p2_uploaded_filename END,i.p2_uploaded_cid::text,i.runtime_engine,"
        " i.updated_at::text,i.p2_claimed_at::text,i.p2_finished_at::text," FULL "," KEEP ","
        " (i.p2_uploaded_filename IS NULL OR octet_length(i.p2_uploaded_filename)<=1024) AND isfinite(i.updated_at) AND isfinite(i.p2_created_at)"
        " AND (i.p2_claimed_at IS NULL OR isfinite(i.p2_claimed_at)) AND (i.p2_finished_at IS NULL OR isfinite(i.p2_finished_at))"
        " FROM operation_inbox i WHERE i.id=$1::uuid AND ($2::uuid IS NULL OR i.task_id=$2::uuid) AND i.p2_state IS NOT NULL"
        " AND ((i.runtime_engine='rust-v2' AND i.stage='publish') OR i.runtime_engine='rust-historical-p2-append')",
        2,(const char *const[]){publish,task},&r,e))goto out;
    if(vr_db_result_rows(r)==0){result=0;goto out;}
    if(captured(r,p))result=1;
out:vr_db_result_free(r);return result;
}
static bool visible(const scope *s,const char *task,bool *exists,vr_error *e){
    vr_db_result *r=NULL;bool ok=read_owned(s,"SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))",
        1,(const char *const[]){task},&r,e)&&vr_db_result_rows(r)==1&&v(r,0);
    if(ok)*exists=flag(r);vr_db_result_free(r);return ok;
}
static bool enabled(const scope *s,vr_error *e){
    vr_db_result *r=NULL;bool ok=read_owned(s,"SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN (value_json->>'bilibili')::boolean ELSE true END FROM app_settings WHERE key='publish.platforms'),true)",
        0,NULL,&r,e)&&flag(r);vr_db_result_free(r);return ok;
}
static bool enabled_tx(const scope *s,vr_db_transaction *tx,vr_db_result **r,vr_error *e){
    return q(s,tx,"SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN (value_json->>'bilibili')::boolean ELSE true END FROM app_settings WHERE key='publish.platforms'),true)",
        0,NULL,r,e)&&flag(*r);
}
static bool row_current(const scope *s,record *p,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=read_owned(s,"SELECT EXISTS(SELECT 1 FROM operation_inbox i WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND i.p2_state='unknown' AND " FULL "=$3)",
        3,(const char *const[]){p->publish,p->task,p->row_sha},&r,e)&&flag(r);
    vr_db_result_free(r);return ok;
}
static bool native_receipt(const scope *s,record *p,char bv[33],vr_error *e){
    char aid[24];snprintf(aid,sizeof(aid),"%" PRId64,p->aid);
    vr_db_result *r=NULL;bool ok=read_owned(s,"SELECT CASE WHEN jsonb_typeof(result->'bvid')='string' AND octet_length(result->>'bvid')<=32 THEN result->>'bvid' END"
        " FROM vr2_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND stage='publish' AND state='succeeded'"
        " AND result->'native_bilibili'='true'::jsonb AND result->'confirmed'='true'::jsonb AND jsonb_typeof(result->'parts')='number' AND result->>'parts'='1' AND jsonb_typeof(result->'aid')='number' AND result->>'aid'=($3::bigint)::text",
        3,(const char *const[]){p->publish,p->task,aid},&r,e)&&vr_db_result_rows(r)==1&&v(r,0)&&bvid(v(r,0))&&copy(bv,33,v(r,0));
    vr_db_result_free(r);return ok;
}
static bool proof(const scope *s,record *p,vr_bili_p2_recovery_proof *proof,vr_error *e){
    if(!own(s,e)||!row_current(s,p,e)||!s->op->current_proof)return false;
    vr_bili_p2_recovery_view w=view(p);char bv[33]={0};
    if(p->historical){
        if(!s->op->historical_execution||!s->op->historical_execution(s->op->context,&w,proof,e)||proof->first_cid<=0)return false;
    }else {
        if(!native_receipt(s,p,bv,e)||!s->op->native_confirmed||!s->op->native_confirmed(s->op->context,&w,proof,e))return false;
    }
    return proof->aid==p->aid&&proof->historical==p->historical&&memchr(proof->bvid,0,sizeof(proof->bvid))&&bvid(proof->bvid)&&
        (p->historical||!strcmp(bv,proof->bvid))&&own(s,e)&&s->op->current_proof(s->op->context,&w,proof,e)&&row_current(s,p,e);
}
static bool observed(const scope *s,record *p,const vr_bili_p2_recovery_proof *proof,vr_bili_p2_recovery_owner *owner,vr_error *e){
    vr_bili_p2_recovery_view w=view(p);
    return s->op->observe_owner&&own(s,e)&&s->op->current_proof(s->op->context,&w,proof,e)&&row_current(s,p,e)&&
        s->op->observe_owner(s->op->context,&w,proof,owner,e)&&owner->aid==p->aid&&owner->p1_cid>0&&
        memchr(owner->bvid,0,sizeof(owner->bvid))&&!strcmp(owner->bvid,proof->bvid)&&
        (!proof->historical||owner->p1_cid==proof->first_cid)&&(owner->pages==1||(owner->pages==2&&p->cid>0&&owner->p2_cid==p->cid&&owner->p2_cid!=owner->p1_cid))&&
        own(s,e)&&s->op->current_proof(s->op->context,&w,proof,e)&&row_current(s,p,e);
}
static void receipt_ids(vr_bili_p2_recovery_receipt *out,const record *p){memcpy(out->publish,p->publish,37);memcpy(out->task,p->task,37);}
static bool empty_receipt(vr_bili_p2_recovery_receipt *r){return r&&!r->publish[0]&&!r->task[0]&&!r->committed&&!r->refs_clean&&!r->body;}
static bool delete_refs(const scope *s,vr_db_transaction *tx,record *p,vr_db_result **r,vr_error *e){
    return q(s,tx,"DELETE FROM storage_object_refs WHERE owner_type='native_bilibili_p2' AND owner_id=$1::uuid",1,(const char *const[]){p->publish},r,e)&&
        q(s,tx,"SELECT NOT EXISTS(SELECT 1 FROM storage_object_refs WHERE owner_type='native_bilibili_p2' AND owner_id=$1::uuid)",1,(const char *const[]){p->publish},r,e)&&flag(*r);
}
static bool lock_exact(const scope *s,vr_db_transaction *tx,record *p,const char *expected_sha,vr_db_result **r,vr_error *e){
    return q(s,tx,"SELECT 1 FROM operation_inbox i WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND " FULL "=$3 FOR UPDATE",
        3,(const char *const[]){p->publish,p->task,expected_sha},r,e)&&vr_db_result_rows(*r)==1;
}
static vr_bili_p2_recovery_result settle(const scope *s,record *p,const char *state,const char *evidence,bool resume,
    const vr_bili_p2_recovery_proof *proof,vr_bili_p2_recovery_receipt *out,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool write_attempted=false;char terminal_sha[65],attempt[16];
    bool published=!strcmp(state,"published"),uploaded=!strcmp(state,"uploaded");vr_bili_p2_recovery_result result=VR_P2_RECOVERY_HELD;
    if(!own(s,e)||(resume&&!enabled(s,e)))return result;
    vr_bili_p2_recovery_view w=view(p);
    if(proof&&(!s->op->current_proof||!s->op->current_proof(s->op->context,&w,proof,e)))return result;
    if(!begin(s,&tx,&r,e)||!lock_exact(s,tx,p,p->row_sha,&r,e))goto done;
    if(proof&&(!own(s,e)||!s->op->current_proof(s->op->context,&w,proof,e)))goto done;
    if(resume&&!enabled_tx(s,tx,&r,e)){result=VR_P2_RECOVERY_CONFLICT;goto done;}
    /* Exact unknown snapshot still locked. The CLI's uploaded continuation
     * is the only branch allowed to increment attempt and clear claim. */
    write_attempted=true;
    if(!q(s,tx,"UPDATE operation_inbox SET p2_state=$3::text,p2_operator_evidence=$4::text,p2_last_error=NULL,"
        " p2_attempt=CASE WHEN $5::boolean AND $3::text='uploaded' THEN p2_attempt+1 ELSE p2_attempt END,"
        " p2_claimed_at=CASE WHEN $5::boolean THEN NULL ELSE p2_claimed_at END,"
        " p2_finished_at=CASE WHEN $3::text='uploaded' THEN NULL ELSE now() END,updated_at=now()"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND p2_state='unknown'",
        5,(const char *const[]){p->publish,p->task,state,evidence,resume?"true":"false"},&r,e)||!one(r))goto done;
    snprintf(attempt,sizeof(attempt),"%d",p->attempt+(resume&&uploaded?1:0));
    /* Full intended post-write verification including unchanged physical
     * P1 receipt/asset/immutable filename+CID and original p2 proof. */
    if(!q(s,tx,"SELECT " FULL "," KEEP " FROM operation_inbox i WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND i.p2_state=$3::text"
        " AND i.p2_operator_evidence=$4::text AND i.p2_last_error IS NULL AND i.p2_attempt=$5::integer"
        " AND i.p2_claimed_at IS NOT DISTINCT FROM $6::timestamptz"
        " AND (CASE WHEN $3::text='uploaded' THEN i.p2_finished_at IS NULL ELSE i.p2_finished_at=now() END) AND i.updated_at=now() FOR UPDATE",
        6,(const char *const[]){p->publish,p->task,state,evidence,attempt,resume?NULL:(*p->claimed?p->claimed:NULL)},&r,e)||
        vr_db_result_rows(r)!=1||!digest(v(r,0))||!copy(terminal_sha,sizeof(terminal_sha),v(r,0))||!v(r,1)||strcmp(v(r,1),p->keep_sha))goto done;
    if(resume&&published&&!delete_refs(s,tx,p,&r,e))goto done;
    if(resume&&published&&!lock_exact(s,tx,p,terminal_sha,&r,e))goto done;
    if(proof&&(!own(s,e)||!s->op->current_proof(s->op->context,&w,proof,e)))goto done;
    if(resume&&!enabled_tx(s,tx,&r,e))goto done;
    if(!commit(s,&tx,e))goto done;
    receipt_ids(out,p);out->committed=true;
    if(resume){out->refs_clean=published;result=VR_P2_RECOVERY_OK;goto done;}
    /* Original resolve deletes refs after terminal commit (distinct from
     * resume's same-tx delete). Re-lock exact terminal row so concurrent
     * explicit retry cannot lose its new pin. */
    result=VR_P2_RECOVERY_COMMITTED_RETAINED;
    if(begin(s,&tx,&r,e)&&lock_exact(s,tx,p,terminal_sha,&r,e)&&delete_refs(s,tx,p,&r,e)&&lock_exact(s,tx,p,terminal_sha,&r,e)&&commit(s,&tx,e)){
        out->refs_clean=true;result=VR_P2_RECOVERY_OK;
    }
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!out->committed&&write_attempted){receipt_ids(out,p);return VR_P2_RECOVERY_UNKNOWN_RETAINED;}
    return result;
}
vr_bili_p2_recovery_result vr_bili_p2_resolve_draft(vr_db_pool *db,const char *marker,const vr_bili_p2_recovery_operator *op,
    vr_bili_p2_recovery_ticket *ticket,const char *task,const char *publish,const char *json,size_t length,const atomic_bool *cancel,vr_bili_p2_recovery_receipt *out,vr_error *e){
    scope s={db,marker,op,cancel,ticket};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"P2 resolution private verification held");e=&hidden;
    if(!empty_receipt(out)||!authority())return VR_P2_RECOVERY_HELD;
    if(!uuid(task)||!uuid(publish))return VR_P2_RECOVERY_INVALID;
    if(!json||!length||length>BODY_MAX)return VR_P2_RECOVERY_INVALID;
    char *private_body=malloc(length);if(!private_body)return VR_P2_RECOVERY_HELD;memcpy(private_body,json,length);
    if(!consume(&s,false,task,publish,private_body,length,0,0)||!own(&s,e)){
        vr_crypto_clear(private_body,length);free(private_body);return VR_P2_RECOVERY_HELD;
    }
    s.marker=ticket->marker;task=ticket->task;publish=ticket->publish;
    bool requested=false;char *evidence=NULL;
    /* Rust typed Json extraction precedes read_task; parse only the exact
     * private copy whose digest the one-use ticket consumed. */
    bool parsed=parse_body(private_body,length,&requested,&evidence);
    vr_crypto_clear(private_body,length);free(private_body);
    if(!parsed)return VR_P2_RECOVERY_INVALID;
    bool exists=false;record p={0};vr_bili_p2_recovery_result result=VR_P2_RECOVERY_HELD;
    if(!visible(&s,task,&exists,e))goto done;
    if(!exists){result=VR_P2_RECOVERY_NOT_FOUND;goto done;}
    if(!evidence_text(evidence,strlen(evidence),true)){result=VR_P2_RECOVERY_INVALID;goto done;}
    int loaded=load(&s,task,publish,&p,e);if(loaded<0)goto done;if(!loaded){result=VR_P2_RECOVERY_NOT_FOUND;goto done;}
    if(strcmp(p.state,"unknown")){result=VR_P2_RECOVERY_CONFLICT;goto done;}
    vr_bili_p2_recovery_proof pr={0};const vr_bili_p2_recovery_proof *proved=NULL;
    if(p.historical||requested){
        if(!proof(&s,&p,&pr,e)){result=VR_P2_RECOVERY_CONFLICT;goto done;}proved=&pr;
    }
    if(p.historical&&!requested){result=VR_P2_RECOVERY_CONFLICT;goto done;}
    if(requested){
        vr_bili_p2_recovery_owner owner={0};
        if(!p.cid||!observed(&s,&p,&pr,&owner,e)||owner.pages!=2){result=VR_P2_RECOVERY_CONFLICT;goto done;}
    }
    result=settle(&s,&p,requested?"published":"failed",evidence,false,proved,out,e);
    if(result==VR_P2_RECOVERY_OK){
        /* Reuse actual read-only public DTO, including historical original
         * dubbing public identity. No false success if readback fails. */
        if(!own(&s,e)||vr_bili_p2_read(db,task,publish,cancel,&out->body,e)!=200){free(out->body);out->body=NULL;result=VR_P2_RECOVERY_COMMITTED_RETAINED;}
    }
done:free(evidence);return result;
}
vr_bili_p2_recovery_result vr_bili_p2_resume_uploaded_draft(vr_db_pool *db,const char *marker,const vr_bili_p2_recovery_operator *op,
    vr_bili_p2_recovery_ticket *ticket,const char *publish,int64_t p1,int64_t p2,const atomic_bool *cancel,vr_bili_p2_recovery_receipt *out,vr_error *e){
    scope s={db,marker,op,cancel,ticket};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"P2 upload resume private verification held");e=&hidden;
    if(!empty_receipt(out)||!authority())return VR_P2_RECOVERY_HELD;
    if(!uuid(publish)||p1<=0||p2<=0||p1==p2)return VR_P2_RECOVERY_INVALID;
    if(!consume(&s,true,NULL,publish,NULL,0,p1,p2)||!own(&s,e))return VR_P2_RECOVERY_HELD;
    s.marker=ticket->marker;publish=ticket->publish;p1=ticket->p1;p2=ticket->p2;
    record r={0};int loaded=load(&s,NULL,publish,&r,e);if(loaded<0)return VR_P2_RECOVERY_HELD;if(!loaded)return VR_P2_RECOVERY_NOT_FOUND;
    if(r.historical||strcmp(r.state,"unknown")||r.cid!=p2||!evidence_text(r.filename,strlen(r.filename),false)||r.attempt>=32||!enabled(&s,e))return VR_P2_RECOVERY_CONFLICT;
    vr_bili_p2_recovery_proof pr={0};vr_bili_p2_recovery_owner owner={0};
    if(!proof(&s,&r,&pr,e)||!observed(&s,&r,&pr,&owner,e)||owner.p1_cid!=p1)return VR_P2_RECOVERY_CONFLICT;
    bool present=owner.pages==2;const char *state=present?"published":"uploaded";
    /* serde_json default map ordering, exact typed evidence and prior attempt. */
    char evidence[256],body[300];
    int n=snprintf(evidence,sizeof(evidence),"{\"aid\":%" PRId64 ",\"already_present\":%s,\"kind\":\"resume_uploaded\",\"p1_cid\":%" PRId64 ",\"p2_cid\":%" PRId64 ",\"prior_attempt\":%d}",
        r.aid,present?"true":"false",p1,p2,r.attempt);
    int m=snprintf(body,sizeof(body),"{\"publish_job_id\":\"%s\",\"aid\":%" PRId64 ",\"state\":\"%s\",\"p1_cid\":%" PRId64 ",\"uploaded_cid\":%" PRId64 ",\"reupload\":false}",
        r.publish,r.aid,state,p1,p2);
    if(n<0||(size_t)n>=sizeof(evidence)||m<0||(size_t)m>=sizeof(body))return VR_P2_RECOVERY_HELD;
    char *response=strdup(body);if(!response)return VR_P2_RECOVERY_HELD;
    vr_bili_p2_recovery_result result=settle(&s,&r,state,evidence,true,&pr,out,e);
    if(result==VR_P2_RECOVERY_OK)out->body=response;else free(response);return result;
}
