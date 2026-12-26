/* Account row locking, pending job reuse and public receipt projection. */
#define RESPONSE_MAX (256U*1024U)
#define TS(f) "to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
 "||CASE WHEN to_char(" f " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
 " WHEN right(to_char(" f " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||to_char(" f " AT TIME ZONE 'UTC','MS')" \
 " ELSE '.'||to_char(" f " AT TIME ZONE 'UTC','US') END||'Z'"
#define SEV(f) "CASE WHEN " f " IS NULL THEN 0 WHEN NOT isfinite(" f ") THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC')>262142 THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"
static unsigned int fail(unsigned int status,const char *detail,char **body){
    *body=strdup(detail);return *body?status:500U;
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r){
    vr_error e={0};vr_db_result_free(*r);*r=NULL;
    /* Never log DB error text or parameters: credentials may be present. */
    bool ok=vr_db_transaction_query(tx,sql,n,p,r,&e);vr_crypto_clear(&e,sizeof(e));return ok;
}
static int flag(vr_db_result *r,size_t column){
    const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,column,NULL):NULL;
    return v&&!strcmp(v,"t")?1:v&&!strcmp(v,"f")?0:-1;
}
static bool text(vr_db_result *r,size_t column,char *out,size_t cap){
    size_t n=0;const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,column,&n):NULL;
    if(!v||n>=cap||memchr(v,0,n))return false;
    memcpy(out,v,n);
    out[n]=0;
    return true;
}
static bool platform(const char *raw,char out[12]){
    if(!raw||strlen(raw)>4096U)return false;
    int32_t n=(int32_t)strlen(raw),i=0,left=-1,right=0;
    while(i<n){int32_t before=i;UChar32 c;U8_NEXT((const uint8_t*)raw,i,n,c);if(c<0)return false;
        if(!u_isUWhiteSpace(c)){if(left<0)left=before;right=i;}}
    if(left<0||right-left>11)return false;
    for(i=left;i<right;++i){char c=raw[i];out[i-left]=c>='A'&&c<='Z'?(char)(c+32):c;}
    out[right-left]=0;
    return !strcmp(out,"douyin")||!strcmp(out,"xiaohongshu")||!strcmp(out,"kuaishou");
}
static int account_busy(vr_db_transaction *tx,const char *id,const char *state,vr_db_result **r){
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox o JOIN accounts a ON a.id=$1::uuid "
      "WHERE o.runtime_engine='rust-sau-login' AND o.status IN ('pending','processing') "
      "AND o.request_json->>'platform'=a.platform::text AND o.request_json->>'account_name'=a.name)",1,&id,r))return -1;
    int b=flag(*r,0);if(b!=0)return b<0?-1:1;
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",1,&id,r))return -1;
    b=flag(*r,0);if(b<0)return -1;return b||!strcmp(state,"checking")?2:0;
}
/* Returns 0 no pending, 1 existing, -1 error. All callers hold account row. */
static int pending(vr_db_transaction *tx,const char *id,vr_db_result **r,char op[37]){
    if(!query(tx,"SELECT id::text FROM operation_inbox WHERE runtime_engine='rust-sau-check' AND status='pending' "
      "AND request_json->>'account_id'=$1 ORDER BY created_at DESC LIMIT 1",1,&id,r))return -1;
    if(!vr_db_result_rows(*r))return 0;
    return text(*r,0,op,37)?1:-1;
}
static bool enqueue(vr_db_transaction *tx,const char *id,vr_db_result **r,char op[37]){
    int found=pending(tx,id,r,op);
    if(found!=0)return found==1;
    return query(tx,"WITH fresh AS MATERIALIZED (SELECT gen_random_uuid() AS id) "
      "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) SELECT id,'sau-account-check:'||$1||':'||id::text,"
      "'rust-sau-check','pending',jsonb_build_object('account_id',$1::text) FROM fresh RETURNING id::text",1,&id,r)&&text(*r,0,op,37);
}
static bool receipt(vr_db_transaction *tx,const char *id,const char *op,vr_db_result **r,char **body){
    const char *p[]={id,op};size_t n=0;
    if(!query(tx,"WITH a AS MATERIALIZED (SELECT *,GREATEST(" SEV("last_checked_at") "," SEV("rotated_at") ") severity FROM accounts WHERE id=$1::uuid) "
      "SELECT CASE WHEN severity=0 THEN jsonb_build_object('account',jsonb_build_object('id',id,'platform',platform::text,'name',name,"
      "'is_active',is_active,'check_state',check_state,'last_checked_at'," TS("last_checked_at") ",'last_check_message',last_check_message,"
      "'rotated_at'," TS("rotated_at") "),'check_job_id',$2::text)::text END FROM a",2,p,r))return false;
    const char *v=vr_db_result_rows(*r)==1U?vr_db_result_value(*r,0,0,&n):NULL;
    if(!v||!n||n>RESPONSE_MAX||memchr(v,0,n))return false;
    *body=strdup(v);return *body!=NULL;
}
