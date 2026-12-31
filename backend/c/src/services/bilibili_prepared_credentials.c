#define _POSIX_C_SOURCE 200809L
#include "bilibili_direct_private.h"
#include "bili_worker_credential_sink.h"
#include "bilibili_native_authority.h"
#include "bili_p2_owner.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>
#include <curl/curl.h>
#if defined(VR_WITH_BILI_NAMED_CHECK) && VR_WITH_BILI_NAMED_CHECK == 1 && defined(VR_WITH_BILI_NAMED_CONTROL) && VR_WITH_BILI_NAMED_CONTROL == 1
#include "videoroll/bilibili_account_control.h"
#include "videoroll/json.h"
#include <time.h>
#endif
#define LIMIT (16U*1024U)
#define JSON_LIMIT (2U*1024U*1024U)
typedef struct {const char *s;size_t n;} span;
static bool trim(span *v){
    size_t start,n;
    if(!vr_management_trim_unicode_space(v->s,v->n,&start,&n))return false;
    v->s+=start;v->n=n;return true;
}
static bool valid(span v){
    if(v.n>LIMIT)return false;
    int32_t pos=0;
    while(pos<(int32_t)v.n){UChar32 ch;U8_NEXT((const uint8_t*)v.s,pos,(int32_t)v.n,ch);
        if(ch<0||u_charType(ch)==U_CONTROL_CHAR)return false;}
    return true;
}
static span cookie_part(span cookie,const char *name){
    span result={0};size_t start=0;
    for(size_t i=0;i<=cookie.n;i++){
        if(i!=cookie.n&&cookie.s[i]!=';')continue;
        span item={cookie.s+start,i-start};start=i+1U;
        if(!trim(&item))continue;
        const char *eq=memchr(item.s,'=',item.n);if(!eq)continue;
        span k={item.s,(size_t)(eq-item.s)},v={eq+1,item.n-(size_t)(eq+1-item.s)};
        if(!trim(&k)||!trim(&v))continue;
        if(k.n==strlen(name)&&!memcmp(k.s,name,k.n))result=v;
    }
    return result;
}

typedef struct {char *s;size_t n;} secret;
static void clear(secret *v){vr_secret_compat_free(v->s,v->n);v->s=NULL;v->n=0;}
static span view(secret v){return(span){v.s?v.s:"",v.n};}
static yyjson_doc *secret_doc(span value,secret *buffer){
    if(!value.s||!value.n||value.n>JSON_LIMIT)return NULL;
    buffer->n=value.n+YYJSON_PADDING_SIZE;
    buffer->s=calloc(buffer->n,1U);
    if(!buffer->s){buffer->n=0;return NULL;}
    memcpy(buffer->s,value.s,value.n);
    return yyjson_read_opts(buffer->s,value.n,YYJSON_READ_INSITU,NULL,NULL);
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_real(v)){double n=yyjson_get_real(v);if(!isfinite(n)||fabs(n)>1e308)return false;}
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static int fail(vr_error *e,int status,const char *message){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:
        status==500?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,"%s",message);return status;
}
static int p2_upstream(vr_error *err){
    return fail(err,502,"upstream temporarily unavailable");
}
static int decoded(span raw,secret *out,bool translation_checked,vr_error *e){
    if(!vr_secret_compat_decode(raw.s,raw.n,&out->s,&out->n,e))
        return e&&e->code==VR_ERROR_INVALID_ARGUMENT?400:e&&e->code==VR_ERROR_OUT_OF_MEMORY?500:502;
    if(translation_checked&&(out->n>LIMIT||(out->n&&(memchr(out->s,'\r',out->n)||memchr(out->s,'\n',out->n)))))
        return fail(e,400,"invalid stored translation token");
    /* Embedded NUL is never accepted into a future HTTP credential. */
    if(out->n&&memchr(out->s,0,out->n))return fail(e,501,"credential exceeds qualified header bounds");
    return 200;
}
static yyjson_val *last(yyjson_val *root,const char *name){
    if(!yyjson_is_obj(root))return NULL;
    yyjson_val *k,*v,*found=NULL;size_t idx,n,len=strlen(name);
    yyjson_obj_foreach(root,idx,n,k,v)if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),name,len))found=v;
    return found;
}
static int decode_field(yyjson_val *root,const char *key,const char *alias,secret *out,vr_error *e){
    yyjson_val *v=last(root,key);
    if(!v&&alias)v=last(root,alias);
    if(!yyjson_is_str(v))return 200;
    return decoded((span){yyjson_get_str(v),yyjson_get_len(v)},out,true,e);
}
static bool same(span a,span b){return a.n==b.n&&(!a.n||!memcmp(a.s,b.s,a.n));}
static bool csrf_valid(span token){
    if(token.n<12||token.n>80)return false;
    for(size_t i=0;i<token.n;i++){
        unsigned char c=(unsigned char)token.s[i];
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z')))return false;
    }
    return true;
}
static bool normal_cookie(span *v){
    if(!trim(v))return false;
    if(v->n>=7U&&!strncasecmp(v->s,"cookie:",7U)){v->s+=7U;v->n-=7U;if(!trim(v))return false;}
    return valid(*v);
}
static bool copy(secret *out,span v){
    out->s=malloc(v.n+1U);if(!out->s)return false;
    memcpy(out->s,v.s,v.n);out->s[v.n]=0;out->n=v.n;return true;
}
typedef struct {
    const char *expected_fingerprint,*expected_binding;
    vr_bili_worker_credential_consumer use;
    void *context;
    bool archive_read;
} sink;
static bool use_credential(const sink *target,span cookie,span csrf,const char *fingerprint,vr_error *e){
    if(!target)return true;
    if(!target->use||!cookie.n||!csrf.n||
       ((fingerprint||target->expected_fingerprint)&&(!fingerprint||!target->expected_fingerprint||strcmp(fingerprint,target->expected_fingerprint))))return false;
    size_t length=8U+cookie.n+csrf.n;if(length>2U*LIMIT+8U)return false;
    unsigned char *bytes=malloc(length);if(!bytes)return false;
    uint64_t n=cookie.n;for(unsigned i=0;i<8U;i++)bytes[7U-i]=(unsigned char)(n>>(8U*i));
    memcpy(bytes+8,cookie.s,cookie.n);memcpy(bytes+8+cookie.n,csrf.s,csrf.n);
    unsigned char d[32];bool ok=vr_crypto_sha256(bytes,length,d);vr_crypto_clear(bytes,length);free(bytes);
    char binding[65]={0};if(ok)for(size_t i=0;i<32U;i++)(void)snprintf(binding+i*2U,3,"%02x",d[i]);
    vr_crypto_clear(d,sizeof(d));
    ok=ok&&(!target->expected_binding||!strcmp(target->expected_binding,binding))&&
       target->use(target->context,cookie.s,cookie.n,csrf.s,csrf.n,binding,e);
    vr_crypto_clear(binding,sizeof(binding));return ok;
}
static bool row_sha(vr_db_result *r,size_t col,char out[65],bool allow_absent){
    const char *v=vr_db_result_value(r,0,col,NULL);if(!v)return false;
    if(allow_absent&&!strcmp(v,"absent")){memcpy(out,v,7);return true;}
    if(strlen(v)!=64)return false;
    for(size_t i=0;i<64;i++)if(!((v[i]>='0'&&v[i]<='9')||(v[i]>='a'&&v[i]<='f')))return false;
    memcpy(out,v,65);return true;
}
static int default_credential(vr_db_pool *db,vr_db_transaction *tx,const vr_config *cfg,const sink *target,char bound[65],vr_error *e){
    if(target&&bound)return fail(e,501,"default worker credential consumer not qualified");
    /* Qualify entire stored Value before projecting only three credential
     * fields. Existing stored origin and startup fallback precedence match. */
    static const char sql[]="WITH credential AS (SELECT value_json FROM app_settings WHERE key='bilibili.auth'),"
      " raw AS (SELECT COALESCE((SELECT value_json FROM credential),'{}'::jsonb) AS value,EXISTS(SELECT 1 FROM credential) AS present)"
      " SELECT CASE WHEN octet_length(value::text)<=2097152 AND NOT jsonb_path_exists(value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
      " AND NOT jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
      " THEN jsonb_build_object('cookie_enc',value->'cookie_enc','sessdata_enc',value->'sessdata_enc','bili_jct_enc',value->'bili_jct_enc')::text END, CASE WHEN NOT $1::boolean THEN NULL WHEN NOT present THEN 'absent' WHEN octet_length(value::text)<=2097152 THEN encode(sha256(convert_to(value::text,'UTF8')),'hex') END FROM raw";
    vr_db_result *row=NULL;yyjson_doc *doc=NULL;
    secret cookie={0},sess={0},jct={0},csrf={0},jsonbuf={0};int status=500;
    const char *params[]={bound?"true":"false"};
    if(tx){
        /* Keep the stored credential stable for this one observation. */
        vr_db_result *lock=NULL;
        bool locked=vr_db_transaction_query(tx,"SELECT key FROM app_settings WHERE key='bilibili.auth' FOR SHARE",0,NULL,&lock,e);
        vr_db_result_free(lock);
        if(!locked)goto done;
        if(!vr_db_transaction_query(tx,sql,1,params,&row,e))goto done;
    }else if(!vr_db_query_params(db,sql,1,params,&row,e))goto done;
    size_t n=0;const char *raw=vr_db_result_value(row,0,0,&n);
    if(!raw||n>JSON_LIMIT||!(doc=secret_doc((span){raw,n},&jsonbuf))){status=fail(e,501,"Bilibili credential record exceeds qualified bounds");goto done;}
    yyjson_val *o=yyjson_doc_get_root(doc);
    status=decode_field(o,"cookie_enc",NULL,&cookie,e);if(status!=200)goto done;
    if(!cookie.n){
        status=decode_field(o,"sessdata_enc",NULL,&sess,e);if(status!=200)goto done;
        status=decode_field(o,"bili_jct_enc",NULL,&jct,e);if(status!=200)goto done;
        clear(&cookie);
        size_t bytes=(sess.n?9U+sess.n:0U)+(sess.n&&jct.n?2U:0U)+(jct.n?9U+jct.n:0U);
        cookie.s=malloc(bytes+1U);if(!cookie.s){status=fail(e,500,"allocation failed");goto done;}
        cookie.n=bytes;size_t at=0;
        if(sess.n){memcpy(cookie.s+at,"SESSDATA=",9);at+=9;memcpy(cookie.s+at,sess.s,sess.n);at+=sess.n;}
        if(sess.n&&jct.n){memcpy(cookie.s+at,"; ",2);at+=2;}
        if(jct.n){memcpy(cookie.s+at,"bili_jct=",9);at+=9;memcpy(cookie.s+at,jct.s,jct.n);}
        cookie.s[bytes]=0;
    }
    span canonical=view(cookie);
    if(!normal_cookie(&canonical)){status=fail(e,400,"invalid Bilibili Cookie header");goto done;}
    if(!canonical.n){
        canonical=(span){cfg->native_bilibili_cookie?cfg->native_bilibili_cookie:"",cfg->native_bilibili_cookie?strlen(cfg->native_bilibili_cookie):0};
        /* Rust startup fallback trims but does not normalize Cookie: prefix.
         * Retain exact usual bytes, hold unsupported header bounds. */
        if(!trim(&canonical)||!valid(canonical)){status=fail(e,501,"startup cookie exceeds qualified header bounds");goto done;}
    }
    if(!canonical.n){status=fail(e,502,"Bilibili Cookie is not configured");goto done;}
    span token=cookie_part(canonical,"bili_jct");
    if(!token.n){
        /* Rust secret(record) is consulted again if embedded CSRF absent. */
        status=decode_field(o,"bili_jct_enc",NULL,&csrf,e);if(status!=200)goto done;
        token=csrf.n?view(csrf):(span){cfg->native_bilibili_csrf?cfg->native_bilibili_csrf:"",cfg->native_bilibili_csrf?strlen(cfg->native_bilibili_csrf):0};
    }
    status=csrf_valid(token)?200:fail(e,400,"Bilibili CSRF token invalid");
    if(status==200&&!use_credential(target,canonical,token,NULL,e))status=fail(e,409,"Bilibili credential binding changed");
    if(status==200&&bound&&!row_sha(row,1,bound,true))status=fail(e,501,"Bilibili auth row digest not qualified");
done:
    clear(&cookie);clear(&sess);clear(&jct);clear(&csrf);
    yyjson_doc_free(doc);clear(&jsonbuf);vr_db_result_free(row);return status;
}
static bool canonical_account(const char *id){
    if(!id||strlen(id)!=36)return false;
    unsigned char b[16];if(!vr_agent_uuid_parse(id,36,b))return false;
    char out[37];
    return snprintf(out,sizeof(out),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36&&!strcmp(out,id);
}
static bool col(vr_db_result *r,size_t i,const char *expected){
    size_t n=0;const char *s=vr_db_result_value(r,0,i,&n);
    return s&&n==strlen(expected)&&!memcmp(s,expected,n);
}
/* Private selected-account resolver. Public direct preparation still requests
 * fingerprint only. The dormant named-check may request a local Cookie
 * copy, and the separately hard-off Worker may consume it synchronously.
 * These paths are mutually exclusive; no raw credential is returned. */
static int selected_credential(vr_db_pool *db,vr_db_transaction *tx,bool lock_row,const char *account,
    char digest[65],secret *transport_cookie,char row_token[16],const sink *target,char bound[65],vr_error *e){
#if !defined(VR_WITH_BILI_NAMED_CHECK) || VR_WITH_BILI_NAMED_CHECK != 1 || !defined(VR_WITH_BILI_NAMED_CONTROL) || VR_WITH_BILI_NAMED_CONTROL != 1
    if((tx&&(!target||!target->archive_read))||lock_row||transport_cookie||row_token)
        return fail(e,501,"named Bilibili account check is not qualified");
#endif
    if(lock_row&&!tx)return fail(e,501,"selected account row lock is not qualified");
    if(target&&((!target->archive_read&&tx)||lock_row||transport_cookie||row_token||bound))
        return fail(e,501,"selected account worker credential consumer not qualified");
    if(bound&&(tx||lock_row||transport_cookie||row_token||target))
        return fail(e,501,"selected account bound credential mode is not qualified");
    if(!canonical_account(account))return fail(e,501,"selected account identity is not qualified");
    vr_db_result *row=NULL;yyjson_doc *doc=NULL;
    secret outer={0},cookie={0},explicit_csrf={0},final_cookie={0},final_csrf={0},jsonbuf={0};int status=500;
    /* Materialize at most this exact selected account and never a secret
     * for inactive, non-Bilibili or oversize rows. Restrict Chrono conversion
     * to finite usual years 1–9999; extreme timestamps remain held. */
    static const char sql[]="SELECT platform::text,is_active::text,CASE WHEN platform::text='bilibili' AND is_active AND octet_length(secrets_encrypted)<=16384 THEN secrets_encrypted END,"
       " CASE WHEN rotated_at IS NULL THEN 'absent' WHEN isfinite(rotated_at) AND rotated_at>='0001-01-01 00:00:00+00'::timestamptz AND rotated_at<'10000-01-01 00:00:00+00'::timestamptz THEN 'valid' ELSE 'held' END,"
       " CASE WHEN rotated_at IS NOT NULL AND isfinite(rotated_at) AND rotated_at>='0001-01-01 00:00:00+00'::timestamptz AND rotated_at<'10000-01-01 00:00:00+00'::timestamptz THEN (extract(epoch FROM rotated_at)*1000000)::bigint::text END";
    static const char bound_sql[]=", CASE WHEN platform::text='bilibili' AND is_active AND octet_length(secrets_encrypted)<=16384 THEN encode(sha256(convert_to(jsonb_build_array(secrets_encrypted,rotated_at AT TIME ZONE 'UTC')::text,'UTF8')),'hex') END";
    char statement[sizeof(sql)+sizeof(bound_sql)+96U];
    int written=snprintf(statement,sizeof(statement),"%s%s FROM accounts WHERE id=$1::uuid%s",
        sql,row_token?", xmin::text":bound?bound_sql:"",lock_row?" FOR UPDATE":target&&target->archive_read?" FOR SHARE":"");
    if(written<0||(size_t)written>=sizeof(statement))goto done;
    if(tx){
        if(!vr_db_transaction_query(tx,statement,1,&account,&row,e))goto done;
    }else if(!vr_db_query_params(db,statement,1,&account,&row,e))goto done;
    if(!vr_db_result_rows(row)){status=fail(e,400,"selected Bilibili account does not exist");goto done;}
    if(!col(row,0,"bilibili")||!col(row,1,"true")){status=fail(e,409,"selected account is inactive or not a Bilibili account");goto done;}
    size_t n=0;const char *encoded=vr_db_result_value(row,0,2,&n);
    if(!encoded||!n||n>LIMIT){status=fail(e,409,"selected Bilibili account has no valid credentials");goto done;}
    status=decoded((span){encoded,n},&outer,false,e);if(status!=200)goto done;
    if(!outer.n){status=fail(e,409,"selected account credentials missing");goto done;}
    span trimmed=view(outer);
    if(!trim(&trimmed)){status=fail(e,501,"selected credential exceeds qualified bounds");goto done;}
    if(trimmed.n&&trimmed.s[0]=='{'){
        doc=secret_doc(view(outer),&jsonbuf);
        if(!doc){status=fail(e,400,"invalid Bilibili account JSON");goto done;}
        yyjson_val *o=yyjson_doc_get_root(doc);
        if(!qualified(o,0)){status=fail(e,501,"selected credential JSON exceeds qualified bounds");goto done;}
        if(!yyjson_is_obj(o)){status=fail(e,400,"Bilibili account credential must be an object");goto done;}
        yyjson_val *v=last(o,"cookie_enc");if(!v)v=last(o,"cookie");
        if(!yyjson_is_str(v)){status=fail(e,400,"Bilibili account Cookie is missing");goto done;}
        status=decoded((span){yyjson_get_str(v),yyjson_get_len(v)},&cookie,true,e);if(status!=200)goto done;
        if(!cookie.n){status=fail(e,400,"empty Bilibili account Cookie");goto done;}
        status=decode_field(o,"bili_jct_enc","bili_jct",&explicit_csrf,e);if(status!=200)goto done;
        span embedded=cookie_part(view(cookie),"bili_jct");
        if(explicit_csrf.n&&embedded.s&&!same(embedded,view(explicit_csrf))){
            status=fail(e,409,"Bilibili account CSRF differs from its Cookie");goto done;
        }
    }else if(!copy(&cookie,view(outer))){status=fail(e,500,"allocation failed");goto done;}
    /* credential_values reads cookie_enc through decode_secret again after
     * selected_publication_credentials reconstructed the temporary record. */
    status=decoded(view(cookie),&final_cookie,true,e);if(status!=200)goto done;
    span canonical=view(final_cookie);
    if(!normal_cookie(&canonical)){status=fail(e,400,"invalid Bilibili Cookie header");goto done;}
    if(!canonical.n){status=fail(e,502,"Bilibili Cookie is not configured");goto done;}
    span token=cookie_part(canonical,"bili_jct"),embedded=token;
    if(!token.n&&explicit_csrf.n){
        status=decoded(view(explicit_csrf),&final_csrf,true,e);if(status!=200)goto done;token=view(final_csrf);
    }
    if(!csrf_valid(token)){status=fail(e,400,"Bilibili CSRF token invalid");goto done;}
    span session=cookie_part(canonical,"SESSDATA");
    if(!session.n||!embedded.s||!same(embedded,token)){
        status=fail(e,400,"selected Bilibili account must contain matching SESSDATA and bili_jct Cookies");goto done;
    }
    bool rotated=col(row,3,"valid");int64_t micros=0;
    if(!rotated&&!col(row,3,"absent")){status=fail(e,501,"selected credential rotation exceeds qualified timestamp bounds");goto done;}
    if(rotated){
        const char *raw=vr_db_result_value(row,0,4,NULL);char *end=NULL;errno=0;
        if(!raw||!*raw){status=fail(e,501,"selected credential rotation exceeds qualified timestamp bounds");goto done;}
        intmax_t parsed=strtoimax(raw,&end,10);
        if(errno||!end||*end||parsed<INT64_MIN||parsed>INT64_MAX){status=fail(e,501,"selected credential rotation exceeds qualified timestamp bounds");goto done;}
        micros=(int64_t)parsed;
    }
    status=vr_bili_selected_cookie_fingerprint(canonical.s,canonical.n,rotated,micros,digest,e)?200:500;
    if(status==200&&row_token){
        size_t token_n=0;const char *token_text=vr_db_result_value(row,0,5,&token_n);
        if(!token_text||!token_n||token_n>=16U){status=fail(e,501,"selected account row version is not qualified");goto done;}
        for(size_t i=0;i<token_n;i++)if(token_text[i]<'0'||token_text[i]>'9'){
            status=fail(e,501,"selected account row version is not qualified");goto done;
        }
        memcpy(row_token,token_text,token_n);row_token[token_n]=0;
    }
    if(status==200&&transport_cookie&&!copy(transport_cookie,canonical))
        status=fail(e,500,"allocation failed");
    if(status==200&&!use_credential(target,canonical,token,digest,e))status=fail(e,409,"Bilibili credential binding changed");
    if(status==200&&bound&&!row_sha(row,5,bound,false))status=fail(e,501,"Bilibili credential row digest not qualified");
done:
    if(status!=200){
        vr_crypto_clear(digest,65U);
        if(row_token)vr_crypto_clear(row_token,16U);
        if(bound)vr_crypto_clear(bound,65U);
        if(transport_cookie)clear(transport_cookie);
    }
    clear(&outer);clear(&cookie);clear(&explicit_csrf);clear(&final_cookie);clear(&final_csrf);
    yyjson_doc_free(doc);clear(&jsonbuf);vr_db_result_free(row);return status;
}
typedef struct {
    int64_t aid,p2_cid,p1_cid;
    const char *bvid;
    const atomic_bool *cancel;
    int observed_status;
    vr_error observed_error;
    char *body;
    size_t length;
} p2_owner_request;
static size_t p2_owner_collect(char *data,size_t size,size_t count,void *opaque){
    p2_owner_request *request=opaque;
    if(size&&count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    if(n>JSON_LIMIT-request->length)return 0;
    char *body=realloc(request->body,request->length+n+1U);
    if(!body)return 0;
    request->body=body;memcpy(body+request->length,data,n);
    request->length+=n;body[request->length]=0;return n;
}
static int p2_owner_progress(void *opaque,curl_off_t total,curl_off_t now,curl_off_t upload,curl_off_t sent){
    (void)total;(void)now;(void)upload;(void)sent;
    p2_owner_request *request=opaque;
    return request->cancel&&atomic_load(request->cancel)?1:0;
}
static bool p2_owner_number(yyjson_val *value,int64_t expected){
    return (yyjson_is_sint(value)&&yyjson_get_sint(value)==expected)||
           (expected>=0&&yyjson_is_uint(value)&&yyjson_get_uint(value)==(uint64_t)expected);
}
static bool p2_rate_limited(yyjson_val *message){
    static const char *const markers[]={"请求频率过高","投稿过于频繁","上传过快","上传视频过快"};
    if(!yyjson_is_str(message))return false;
    const char *text=yyjson_get_str(message),*end=text+yyjson_get_len(message);
    while(text<end){
        for(size_t i=0;i<sizeof(markers)/sizeof(markers[0]);i++)
            if(strstr(text,markers[i]))return true;
        const char *nul=memchr(text,0,(size_t)(end-text));
        if(!nul)break;
        text=nul+1;
    }
    return false;
}
static int p2_owner_validate(p2_owner_request *request,yyjson_val *root,vr_error *err){
    yyjson_val *data=last(root,"data"),*archive=last(data,"archive"),*videos=last(data,"videos");
    if(!p2_owner_number(last(root,"code"),0)||!archive||!videos||
       p2_rate_limited(last(root,"message"))||p2_rate_limited(last(root,"msg")))
        return p2_upstream(err);
    if(!p2_owner_number(last(archive,"aid"),request->aid)||!yyjson_is_arr(videos))
        return fail(err,409,"conflict: owner archive identity mismatch");
    yyjson_val *bvid=last(archive,"bvid");
    if(request->p1_cid&&(!p2_owner_number(last(yyjson_arr_get(videos,0),"cid"),request->p1_cid)||
       (request->bvid&&yyjson_is_str(bvid)&&!same((span){yyjson_get_str(bvid),yyjson_get_len(bvid)},(span){request->bvid,strlen(request->bvid)}))))
        return fail(err,409,"conflict: historical P1 owner-side identity mismatch");
    if(yyjson_arr_size(videos)==1U)
        return fail(err,409,"conflict: author-side archive does not have the expected P2 CID");
    if(yyjson_arr_size(videos)!=2U||!p2_owner_number(last(yyjson_arr_get(videos,1),"cid"),request->p2_cid))
        return fail(err,409,"conflict: owner archive has unexpected parts; do not overwrite or append P3");
    return 200;
}
static bool p2_owner_get(void *opaque,const char *cookie,size_t cookie_length,
                        const char *csrf,size_t csrf_length,const char binding[65],vr_error *error){
    (void)csrf;(void)csrf_length;(void)binding;(void)error;
    p2_owner_request *request=opaque;
    vr_error *err=&request->observed_error;
    CURL *easy=NULL;struct curl_slist *headers=NULL;yyjson_doc *doc=NULL;
    char *header_cookie=NULL,url[128];long code=0;
    request->observed_status=502;
    if(p2_owner_progress(request,0,0,0,0)||!vr_curl_runtime_init(NULL))goto done;
    int length=snprintf(url,sizeof(url),"https://member.bilibili.com/x/vupre/web/archive/view?aid=%" PRId64,request->aid);
    if(length<=0||(size_t)length>=sizeof(url))goto done;
    header_cookie=malloc(cookie_length+1U);
    if(!header_cookie)goto done;
    memcpy(header_cookie,cookie,cookie_length);header_cookie[cookie_length]=0;
    easy=curl_easy_init();headers=curl_slist_append(NULL,"Origin: https://member.bilibili.com");
    if(!easy||!headers||
       curl_easy_setopt(easy,CURLOPT_URL,url)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROTOCOLS_STR,"https")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_HTTPGET,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROXY,"")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_SSL_VERIFYPEER,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_SSL_VERIFYHOST,2L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOSIGNAL,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_TIMEOUT_MS,8000L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_CONNECTTIMEOUT_MS,2500L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOPROGRESS,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFOFUNCTION,p2_owner_progress)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFODATA,request)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)JSON_LIMIT)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_COOKIE,header_cookie)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_HTTPHEADER,headers)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_REFERER,"https://member.bilibili.com/")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_USERAGENT,"Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/131 Safari/537.36")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEFUNCTION,p2_owner_collect)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEDATA,request)!=CURLE_OK||
       curl_easy_perform(easy)!=CURLE_OK||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<200||code>=300||
       !request->body||!(doc=yyjson_read(request->body,request->length,0)))goto done;
    request->observed_status=p2_owner_validate(request,yyjson_doc_get_root(doc),err);
done:
    if(easy)curl_easy_cleanup(easy);
    curl_slist_free_all(headers);
    vr_secret_compat_free(header_cookie,cookie_length);
    yyjson_doc_free(doc);
    vr_secret_compat_free(request->body,request->length);
    request->body=NULL;
    if(request->cancel&&atomic_load(request->cancel))
        request->observed_status=fail(err,503,"P2 resolution interrupted");
    else if(request->observed_status!=200&&!err->message[0])p2_upstream(err);
    return request->observed_status==200;
}
int vr_bili_p2_owner_matches(vr_db_pool *db,vr_db_transaction *tx,const vr_config *cfg,
    int64_t aid,int64_t p2_cid,int64_t p1_cid,const char *p1_bvid,const char *account,
    const char *fingerprint,const char *binding,const atomic_bool *cancel,vr_error *err){
    if(!cfg->native_bilibili_allowed)return p2_upstream(err);
    const char *base=cfg->native_bilibili_api_base;
    if(base&&strcmp(base,"https://member.bilibili.com")&&strcmp(base,"https://member.bilibili.com/"))
        return fail(err,400,"invalid input: P2 creator archive verification requires the official HTTPS origin");
    if(!tx||aid<=0||p2_cid<=0||(account&&!fingerprint))
        return fail(err,409,"conflict: P2 archive verification identity is incomplete");
    p2_owner_request request={.aid=aid,.p2_cid=p2_cid,.p1_cid=p1_cid,.bvid=p1_bvid,.cancel=cancel};
    sink target={fingerprint,binding,p2_owner_get,&request,true};
    char digest[65]={0};
    int status=account?selected_credential(db,tx,false,account,digest,NULL,NULL,&target,NULL,err):
        default_credential(db,tx,cfg,&target,NULL,err);
    vr_crypto_clear(digest,sizeof(digest));
    if(request.observed_status&&request.observed_status!=200){
        if(err)*err=request.observed_error;
        return request.observed_status;
    }
    if(status==502||status==501)return p2_upstream(err);
    if(err&&(status==400||status==409)){
        vr_error reason=*err;
        vr_error_set(err,reason.code,"%s: %s",status==400?"invalid input":"conflict",reason.message);
    }
    return status;
}
int vr_bili_prepared_credential_fingerprint_v1(vr_db_pool *db,const vr_config *cfg,
    const char *account,bool *has,char output[65],vr_error *e){
    if(!output||!has)return fail(e,500,"internal server error");
    output[0]=0;*has=false;
    if(!db||!cfg)return fail(e,500,"internal server error");
    int status=account?selected_credential(db,NULL,false,account,output,NULL,NULL,NULL,NULL,e):default_credential(db,NULL,cfg,NULL,NULL,e);
    if(status==200&&account)*has=true;
    if(status!=200)output[0]=0;
    return status;
}
int vr_bili_prepared_credential_fingerprint(vr_db_pool *db,const vr_config *cfg,
    const char *account,bool *has,char output[65],vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    if(!output||!has)return fail(e,500,"internal server error");
    output[0]=0;*has=false;
    return fail(e,501,"Bilibili direct preparation is not enabled");
#else
    return vr_bili_prepared_credential_fingerprint_v1(db,cfg,account,has,output,e);
#endif
}
#if defined(VR_WITH_BILI_NAMED_CHECK) && VR_WITH_BILI_NAMED_CHECK == 1 && defined(VR_WITH_BILI_NAMED_CONTROL) && VR_WITH_BILI_NAMED_CONTROL == 1
/* Named-account profile checks use a fixed official HTTPS member endpoint. */
typedef struct {const atomic_bool *cancel,*stopping;int64_t deadline;} named_check_control;
typedef struct {char *body;size_t length;} named_check_capture;
static int64_t named_now(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||
       (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool named_stopped(const named_check_control *c){
    int64_t now=named_now();
    return !c||!c->cancel||!c->stopping||now<0||now>=c->deadline||
        atomic_load(c->cancel)||atomic_load(c->stopping);
}
static int named_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return named_stopped(opaque)?1:0;
}
static size_t named_collect(char *input,size_t size,size_t count,void *opaque){
    named_check_capture *out=opaque;
    if(size&&count>SIZE_MAX/size)return 0U;
    size_t n=size*count;if(n>JSON_LIMIT-out->length)return 0U;
    memcpy(out->body+out->length,input,n);out->length+=n;out->body[out->length]=0;return n;
}
static bool named_fetch(const secret *cookie,named_check_capture *out,named_check_control *control,vr_error *e){
    if(named_stopped(control)||!cookie||!cookie->s||!cookie->n||!vr_curl_runtime_init(e))return false;
    out->body=calloc(JSON_LIMIT+1U,1U);if(!out->body)return false;
    CURL *easy=curl_easy_init();bool okay=false;long status=0;
    int64_t now=named_now();
    if(!easy||now<0||control->deadline<=now||named_stopped(control))goto done;
    int64_t remaining=control->deadline-now;
    long timeout=remaining>15000?15000L:(long)remaining;
    if(curl_easy_setopt(easy,CURLOPT_URL,"https://api.bilibili.com/x/member/web/account")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROTOCOLS_STR,"https")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_MAXREDIRS,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROXY,"")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOPROXY,"*")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_SSL_VERIFYPEER,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_SSL_VERIFYHOST,2L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_TIMEOUT_MS,timeout)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_CONNECTTIMEOUT_MS,timeout)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOPROGRESS,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFOFUNCTION,named_progress)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFODATA,control)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOSIGNAL,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_VERBOSE,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_USERAGENT,"videoroll/0.1")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_COOKIE,cookie->s)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)JSON_LIMIT)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEFUNCTION,named_collect)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEDATA,out)!=CURLE_OK)goto done;
    if(curl_easy_perform(easy)!=CURLE_OK||named_stopped(control)||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK||
       status<200||status>=300)goto done;
    okay=true;
done:
    if(easy)curl_easy_cleanup(easy);
    if(!okay)vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili metadata service rejected the request");
    return okay;
}
static bool named_positive_mid(yyjson_val *v){
    if(yyjson_is_int(v)){
        if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);return n>0U&&n<=INT64_MAX;}
        return yyjson_get_sint(v)>0;
    }
    if(!yyjson_is_str(v))return false;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),i=0;
    if(n&&s[0]=='+')++i;
    if(i==n)return false;
    uint64_t value=0;
    for(;i<n;++i){
        if(s[i]<'0'||s[i]>'9')return false;
        unsigned digit=(unsigned)(s[i]-'0');
        if(value>((uint64_t)INT64_MAX-digit)/10U)return false;
        value=value*10U+digit;
    }
    return value>0U;
}
/* This pass preserves Rust's provider error precedence before a second
 * account query. B111 repeats typed projection only after the true second
 * fingerprint exists. A provider response reflecting credential text into
 * uname is refused before any receipt or persisted label. */
static bool contains_span(span text,span needle){
    if(!needle.n||needle.n>text.n)return false;
    /* uname is bounded here to 4096 bytes, so comparison is bounded. */
    for(size_t i=0;i<=text.n-needle.n;i++)
        if(!memcmp(text.s+i,needle.s,needle.n))return true;
    return false;
}
static int named_profile_precheck(const named_check_capture *body,const secret *cookie,vr_error *e){
    yyjson_doc *doc=yyjson_read(body->body,body->length,0U);
    if(!doc)return fail(e,502,"Bilibili metadata returned invalid JSON");
    yyjson_val *root=yyjson_doc_get_root(doc);int status=502;
    if(!qualified(root,0)){status=fail(e,501,"Bilibili profile exceeds qualified bounds");goto done;}
    yyjson_val *code=yyjson_is_obj(root)?last(root,"code"):NULL;
    if(!yyjson_is_int(code)||(yyjson_is_uint(code)?yyjson_get_uint(code)!=0U:yyjson_get_sint(code)!=0)){
        status=fail(e,401,"not authorized");goto done;
    }
    yyjson_val *data=last(root,"data");
    if(!yyjson_is_obj(data)){status=fail(e,502,"Bilibili profile is incomplete");goto done;}
    if(!named_positive_mid(last(data,"mid"))){status=fail(e,502,"Bilibili account mid missing");goto done;}
    yyjson_val *value=last(data,"uname");
    if(!yyjson_is_str(value)){status=fail(e,502,"Bilibili account name missing");goto done;}
    span uname={yyjson_get_str(value),yyjson_get_len(value)};
    if(!trim(&uname)||!uname.n){status=fail(e,502,"Bilibili account name missing");goto done;}
    if(uname.n>4096U||memchr(uname.s,0,uname.n)){
        status=fail(e,501,"Bilibili profile exceeds qualified label bounds");goto done;
    }
    span canonical=view(*cookie);
    if(contains_span(uname,canonical)||contains_span(uname,cookie_part(canonical,"SESSDATA"))||
       contains_span(uname,cookie_part(canonical,"bili_jct"))){
        status=fail(e,502,"Bilibili profile is incomplete");goto done;
    }
    status=200;
done:
    yyjson_doc_free(doc);return status;
}
static bool digest_bytes(const char hex[65],unsigned char out[32]){
    for(size_t i=0;i<32U;++i){unsigned value=0;
        for(size_t j=0;j<2;++j){
            unsigned char c=(unsigned char)hex[2U*i+j];
            unsigned d=c>='0'&&c<='9'?(unsigned)(c-'0'):
                       c>='a'&&c<='f'?(unsigned)(c-'a'+10):16U;
            if(d>15U)return false;
            value=16U*value+d;
        }
        out[i]=(unsigned char)value;
    }
    return hex[64]=='\0';
}
#endif

int vr_bilibili_named_account_check(vr_db_pool *db,const char *account_id,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    char **response,vr_error *e){
#if !defined(VR_WITH_BILI_NAMED_CHECK) || VR_WITH_BILI_NAMED_CHECK != 1 || !defined(VR_WITH_BILI_NAMED_CONTROL) || VR_WITH_BILI_NAMED_CONTROL != 1
    (void)db;(void)account_id;(void)cancel;(void)stopping;(void)deadline_ms;
    if(response)*response=NULL;
    return fail(e,501,"named Bilibili account check is not qualified");
#else
    /* No caller/route in this draft. Only trusted internal canonical account
     * identity could reach the explicit selected resolver; no default Cookie. */
    if(!response||!db||!e)return 500;
    *response=NULL;vr_error_clear(e);
    if(!canonical_account(account_id))return fail(e,501,"selected account identity is not qualified");
    named_check_control ctl={cancel,stopping,deadline_ms};
    if(named_stopped(&ctl))return fail(e,502,"Bilibili account check interrupted");
    secret cookie={0};named_check_capture profile={0};
    char before_hex[65]={0},after_hex[65]={0},before_row[16]={0},after_row[16]={0};
    unsigned char before[32]={0},after[32]={0};
    char *fields=NULL,*label=NULL;vr_json_document *receipt=NULL;vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    int status=500;
    /* Bound the first read and release it before making the request. No
     * connection or account row lock is held during the provider check. */
    if(!vr_db_transaction_begin(db,&tx,e))goto done;
    if(!vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    status=selected_credential(db,tx,false,account_id,before_hex,&cookie,before_row,NULL,NULL,e);
    if(status!=200)goto done;
    status=500;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    if(!named_fetch(&cookie,&profile,&ctl,e)){status=fail(e,502,"Bilibili metadata service rejected the request");goto done;}
    status=named_profile_precheck(&profile,&cookie,e);
    clear(&cookie);if(status!=200)goto done;
    if(named_stopped(&ctl)){status=fail(e,502,"Bilibili account check interrupted");goto done;}
    status=500;
    if(!vr_db_transaction_begin(db,&tx,e))goto done;
    /* No credential params in this transaction, only selected identity and
     * later profile label. Still bound query/server logs independently. */
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL lock_timeout='3s'",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    /* Hold exact selected row lock across second resolution and write. The
     * row token adds conservative stale-state rejection to original digest
     * comparison, including a concurrent replacement with identical Cookie. */
    status=selected_credential(db,tx,true,account_id,after_hex,NULL,after_row,NULL,NULL,e);
    if(status!=200)goto done;
    if(!digest_bytes(before_hex,before)||!digest_bytes(after_hex,after)){status=fail(e,500,"credential fingerprint failed");goto done;}
    if(strcmp(before_row,after_row)||!vr_crypto_constant_time_equal(before,after,32U)){
        status=fail(e,409,"Bilibili account changed during verification");goto done;
    }
    status=vr_bilibili_named_check_prepare(account_id,profile.body,profile.length,before,after,&fields,&label,e);
    if(status!=200)goto done;
    if(named_stopped(&ctl)){status=fail(e,502,"Bilibili account check interrupted");goto done;}
    status=500;
    /* Profile came only from our fixed transport, and both proofs were
     * computed internally. No externally supplied digest/profile. */
    static const char update[]=
        "UPDATE accounts SET check_state='valid',last_check_message=$2,last_checked_at=now()"
        " WHERE id=$1::uuid AND platform='bilibili'::platform AND is_active=true"
        " AND xmin::text=$3 RETURNING id";
    if(!vr_db_transaction_query(tx,update,3,(const char *const[]){account_id,label,after_row},&row,e))goto done;
    if(vr_db_result_rows(row)!=1U){status=fail(e,409,"Bilibili account no longer active");goto done;}
    vr_db_result_free(row);row=NULL;
    size_t n=0;
    if(!vr_json_parse(fields,strlen(fields),JSON_LIMIT,&receipt,e)||
       !vr_json_object_set_string(receipt,"check_state","valid",5U,e)||
       !vr_json_write(receipt,response,&n,e))goto done;
    if(named_stopped(&ctl)){status=fail(e,502,"Bilibili account check interrupted");goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    clear(&cookie);if(profile.body){vr_crypto_clear(profile.body,JSON_LIMIT+1U);free(profile.body);}
    vr_crypto_clear(before_hex,sizeof(before_hex));vr_crypto_clear(after_hex,sizeof(after_hex));
    vr_crypto_clear(before,sizeof(before));vr_crypto_clear(after,sizeof(after));
    vr_crypto_clear(before_row,sizeof(before_row));vr_crypto_clear(after_row,sizeof(after_row));
    free(fields);free(label);vr_json_document_free(receipt);
    if(status!=200){free(*response);*response=NULL;}
    if(status==500&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"Bilibili account check failed");
    return status;
#endif
}

int vr_bili_worker_consume_credential(vr_db_pool *db,const vr_config *cfg,const char *marker,const char *account,
    const char *fingerprint,const char *binding,vr_bili_worker_credential_consumer consumer,void *ctx,vr_error *e){
#ifndef VR_BILI_PRODUCTION_WORKER
    (void)db;(void)cfg;(void)marker;(void)account;(void)fingerprint;(void)binding;(void)consumer;(void)ctx;
    return fail(e,501,"Bilibili Worker credential consumer not qualified");
#else
    if(!db||!cfg||!cfg->native_bilibili_allowed||!consumer||!canonical_account(marker)||
       (account&&(!canonical_account(account)||!fingerprint))||(!account&&fingerprint))
        return fail(e,409,"Bilibili Worker credential identity missing");
    /* The ticket is issued only by the queue's atomic claim. Require its
     * still-current workflow, direct intent, and exact selected identity. */
    vr_db_result *r=NULL;bool qualified=vr_db_query_params(db,"SELECT " VR_BILI_NATIVE_LEASE_SQL "$1::uuid AND EXISTS ("
        " SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id JOIN publish_jobs p ON p.task_id=t.id"
        " JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text"
        " WHERE w.id=bj.workflow_id AND t.id=bj.task_id AND w.generation=bj.generation AND w.state='running' AND w.current_stage='publish'"
        " AND t.runtime_owner='rust' AND t.status='publishing' AND t.stopped_status IS NULL"
        " AND p.id::text=w.configuration#>>'{bilibili_direct_v1,publish_job_id}' AND " VR_BILI_DIRECT_SCOPE " AND p.platform='bilibili'"
        " AND p.state='submitting' AND p.lease_owner='rust-v2' AND p.lease_until>clock_timestamp()"
        " AND i.runtime_engine='python' AND i.status='processing' AND i.lease_owner='rust-v2' AND i.lease_until>clock_timestamp()"
        " AND p.account_id IS NOT DISTINCT FROM $2::uuid AND p.bili_account_id IS NOT DISTINCT FROM $2::uuid"
        " AND w.configuration#>>'{bilibili_direct_v1,account_id}' IS NOT DISTINCT FROM $2::uuid::text"
        " AND w.configuration#>>'{bilibili_direct_v1,cookie_fingerprint}' IS NOT DISTINCT FROM $3::text))",
        3,(const char *const[]){marker,account,fingerprint},&r,e)&&
        vr_db_result_rows(r)==1U&&col(r,0,"t");vr_db_result_free(r);
    if(!qualified)return fail(e,409,"Bilibili Worker active credential lease missing");
    sink target={fingerprint,binding,consumer,ctx,false};char digest[65]={0};
    int status=account?selected_credential(db,NULL,false,account,digest,NULL,NULL,&target,NULL,e):default_credential(db,NULL,cfg,&target,NULL,e);
    vr_crypto_clear(digest,sizeof(digest));return status;
#endif
}

#ifdef VR_BILI_PRODUCTION_WORKER
int vr_bili_followup_credential(vr_db_pool *db,const vr_config *cfg,const char *stage,const char *claim,bool subtitle,
    vr_bili_worker_credential_consumer consumer,void *ctx,vr_error *e){
    if(!db||!cfg||!cfg->native_bilibili_allowed||!consumer||!canonical_account(stage)||!claim||!*claim||
       (subtitle&&(!cfg->native_bilibili_subtitles||!canonical_account(claim))))return fail(e,409,"Bilibili continuation claim missing");
    static const char sql[]=
        "SELECT p.account_id::text,w.configuration#>>'{bilibili_direct_v1,cookie_fingerprint}',"
        " j.result_json#>>'{publication_binding,credential_sha256}' FROM operation_inbox j"
        " JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id"
        " JOIN tasks t ON t.id=j.task_id AND t.runtime_owner='rust' AND t.stopped_status IS NULL"
        " JOIN publish_jobs p ON p.task_id=j.task_id AND p.id::text=w.configuration#>>'{bilibili_direct_v1,publish_job_id}'"
        " WHERE j.id=$1::uuid AND j.runtime_engine='rust-v2' AND j.stage='publish' AND j.status='succeeded'"
        " AND j.result_json @> '{\"confirmed\":true,\"native_bilibili\":true}'::jsonb"
        " AND t.status<>'canceled' AND p.state='published' AND p.platform='bilibili'"
        " AND p.bvid=j.result_json->>'bvid' AND p.aid=j.result_json->>'aid'"
        " AND p.account_id IS NOT DISTINCT FROM p.bili_account_id"
        " AND p.account_id::text IS NOT DISTINCT FROM w.configuration#>>'{bilibili_direct_v1,account_id}'"
        " AND p.account_id::text IS NOT DISTINCT FROM j.result_json#>>'{publication_binding,account_id}'"
        " AND NOT COALESCE((SELECT value_json->'bilibili'='false'::jsonb FROM app_settings WHERE key='publish.platforms'),false)"
        " AND CASE WHEN $3::boolean THEN j.bili_sync_state IN ('running','submitting') AND j.bili_sync_lease_token::text=$2::text"
        " AND isfinite(j.bili_sync_lease_until) AND j.bili_sync_lease_until>clock_timestamp()"
        " AND j.bili_sync_aid::text=p.aid AND j.bili_sync_bvid=p.bvid"
        " ELSE j.p2_state IN ('uploading','submitting') AND j.p2_claimed_at::text=$2::text AND j.p2_aid::text=p.aid"
        " AND j.p2_claimed_at>clock_timestamp()-interval '30 minutes' END";
    vr_db_result *r=NULL;int status=409;
    if(!vr_db_query_params(db,sql,3,(const char *const[]){stage,claim,subtitle?"true":"false"},&r,e)||vr_db_result_rows(r)!=1U)goto done;
    const char *account=vr_db_result_value(r,0,0,NULL),*fp=vr_db_result_value(r,0,1,NULL),*binding=vr_db_result_value(r,0,2,NULL);
    /* A nontransactional result pins the only worker connection. Copy the
     * identity before looking up the credential on that same pool. */
    char id[37]={0},fingerprint[65]={0},expected[65];
    if(!binding||strlen(binding)!=64U||(account&&(!canonical_account(account)||!fp||strlen(fp)!=64U))||(!account&&fp))goto done;
    if(account){memcpy(id,account,sizeof(id));memcpy(fingerprint,fp,sizeof(fingerprint));}
    memcpy(expected,binding,sizeof(expected));
    vr_db_result_free(r);r=NULL;
    sink target={*id?fingerprint:NULL,expected,consumer,ctx,false};char digest[65]={0};
    status=*id?selected_credential(db,NULL,false,id,digest,NULL,NULL,&target,NULL,e):default_credential(db,NULL,cfg,&target,NULL,e);
    vr_crypto_clear(digest,sizeof(digest));
done:
    vr_db_result_free(r);return status;
}
#endif
int vr_bili_prepared_credential_fingerprint_bound_draft(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,
    const char *task,const char *account,bool *has,char output[65],char bound[65],const atomic_bool *cancel,vr_error *e){
    if(!output||!bound||output[0]||bound[0]||!has)return fail(e,501,"Bilibili bound credential output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    return fail(e,501,"Bilibili locked credential proof not qualified");
#else
    int authority=vr_publish_media_direct_scope_verify_draft(scope,db,cfg,task,cancel,e);if(authority!=200)return authority;
    *has=false;
    int status=account?selected_credential(db,NULL,false,account,output,NULL,NULL,NULL,bound,e):default_credential(db,NULL,cfg,NULL,bound,e);
    if(status==200&&account)*has=true;
    if(status!=200){output[0]=0;bound[0]=0;}
    return status;
#endif
}
