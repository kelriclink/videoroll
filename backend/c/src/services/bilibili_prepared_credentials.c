#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>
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
static int default_credential(vr_db_pool *db,const vr_config *cfg,vr_error *e){
    /* Qualify entire stored Value before projecting only three credential
     * fields. Existing stored origin and startup fallback precedence match. */
    static const char sql[]="WITH raw AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb) AS value)"
      " SELECT CASE WHEN octet_length(value::text)<=2097152 AND NOT jsonb_path_exists(value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
      " AND NOT jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
      " THEN jsonb_build_object('cookie_enc',value->'cookie_enc','sessdata_enc',value->'sessdata_enc','bili_jct_enc',value->'bili_jct_enc')::text END FROM raw";
    vr_db_result *row=NULL;yyjson_doc *doc=NULL;
    secret cookie={0},sess={0},jct={0},csrf={0},jsonbuf={0};int status=500;
    if(!vr_db_query_params(db,sql,0,NULL,&row,e))goto done;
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
static int selected_credential(vr_db_pool *db,const char *account,char digest[65],vr_error *e){
    if(!canonical_account(account))return fail(e,501,"selected account identity is not qualified");
    vr_db_result *row=NULL;yyjson_doc *doc=NULL;
    secret outer={0},cookie={0},explicit_csrf={0},final_cookie={0},final_csrf={0},jsonbuf={0};int status=500;
    /* Materialize at most this exact selected account and never a secret
     * for inactive, non-Bilibili or oversize rows. Restrict Chrono conversion
     * to finite usual years 1–9999; extreme timestamps remain held. */
    static const char sql[]="SELECT platform::text,is_active::text,CASE WHEN platform::text='bilibili' AND is_active AND octet_length(secrets_encrypted)<=16384 THEN secrets_encrypted END,"
       " CASE WHEN rotated_at IS NULL THEN 'absent' WHEN isfinite(rotated_at) AND rotated_at>='0001-01-01 00:00:00+00'::timestamptz AND rotated_at<'10000-01-01 00:00:00+00'::timestamptz THEN 'valid' ELSE 'held' END,"
       " CASE WHEN rotated_at IS NOT NULL AND isfinite(rotated_at) AND rotated_at>='0001-01-01 00:00:00+00'::timestamptz AND rotated_at<'10000-01-01 00:00:00+00'::timestamptz THEN (extract(epoch FROM rotated_at)*1000000)::bigint::text END FROM accounts WHERE id=$1::uuid";
    if(!vr_db_query_params(db,sql,1,&account,&row,e))goto done;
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
done:
    clear(&outer);clear(&cookie);clear(&explicit_csrf);clear(&final_cookie);clear(&final_csrf);
    yyjson_doc_free(doc);clear(&jsonbuf);vr_db_result_free(row);return status;
}
int vr_bili_prepared_credential_fingerprint(vr_db_pool *db,const vr_config *cfg,
    const char *account,bool *has,char output[65],vr_error *e){
    if(!output||!has)return fail(e,500,"internal server error");
    output[0]=0;*has=false;
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    return fail(e,501,"Bilibili direct preparation is not enabled");
#endif
    if(!db||!cfg)return fail(e,500,"internal server error");
    int status=account?selected_credential(db,account,output,e):default_credential(db,cfg,e);
    if(status==200&&account)*has=true;
    if(status!=200)output[0]=0;
    return status;
}
