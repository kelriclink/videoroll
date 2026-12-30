#include "videoroll/bilibili_auth.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#define LIMIT (16U*1024U)
#define JSON_LIMIT (2U*1024U*1024U)
#define NAMED_COOKIE_PREFIX "dbplain:v1:"
typedef struct {const char *s;size_t n;} span;
static const char *keys[]={"cookie_enc","sessdata_enc","bili_jct_enc"};
static const char *fields[]={"cookie","sessdata","bili_jct"};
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
static bool set_secret(vr_json_document *record,const char *field,span v,vr_error *e){
    if(!v.n)return !vr_json_object_has(record,field)||vr_json_object_remove(record,field,e);
    /* preserve Rust exact byte content; do not re-trim cookie components later */
    static const char prefix[]="dbplain:v1:";
    size_t n=sizeof(prefix)-1U+v.n;
    char *encoded=malloc(n+1U);
    if(!encoded){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return false;}
    memcpy(encoded,prefix,sizeof(prefix)-1U);memcpy(encoded+sizeof(prefix)-1U,v.s,v.n);encoded[n]=0;
    bool ok=vr_json_object_set_string(record,field,encoded,n,e);
    vr_secret_compat_free(encoded,n);return ok;
}
static bool read_secret(vr_json_document *record,const char *key,char **plain,size_t *n,vr_error *e){
    const char *raw;size_t len;
    *plain=NULL;*n=0;
    if(!vr_json_object_string(record,key,&raw,&len))return true;
    if(!vr_secret_compat_decode(raw,len,plain,n,e))return false;
    if(*n>LIMIT||(*n&&(memchr(*plain,'\r',*n)||memchr(*plain,'\n',*n)))){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored translation token");return false;
    }
    return true;
}
/* One cookie assembly contract for legacy storage and the fixed owned
 * projection. The latter only permits in-memory dbplain/empty fields, never
 * legacy Fernet key-file access under a deadline claim. */
typedef bool (*cookie_reader)(void *,const char *,char **,size_t *,vr_error *);
static bool cookie_assemble(cookie_reader reader,void *context,char **header,size_t *length,vr_error *e){
    char *cookie=NULL,*sess=NULL,*jct=NULL;size_t n=0,sn=0,jn=0;
    bool ok=false;*header=NULL;*length=0;
    if(!reader(context,keys[0],&cookie,&n,e))goto done;
    if(!n){
        vr_secret_compat_free(cookie,n);cookie=NULL;
        if(!reader(context,keys[1],&sess,&sn,e)||!reader(context,keys[2],&jct,&jn,e))goto done;
        n=(sn?9U+sn:0U)+(sn&&jn?2U:0U)+(jn?9U+jn:0U);
        cookie=malloc(n+1U);
        if(!cookie){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
        size_t off=0;
        if(sn){memcpy(cookie+off,"SESSDATA=",9U);off+=9U;memcpy(cookie+off,sess,sn);off+=sn;}
        if(sn&&jn){memcpy(cookie+off,"; ",2U);off+=2U;}
        if(jn){memcpy(cookie+off,"bili_jct=",9U);off+=9U;memcpy(cookie+off,jct,jn);}
        cookie[n]=0;
    }
    span v={cookie,n};
    if(!trim(&v)){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili Cookie header");goto done;}
    if(v.n>=7U&&!strncasecmp(v.s,"cookie:",7U)){v.s+=7U;v.n-=7U;if(!trim(&v))goto invalid;}
    if(!valid(v))goto invalid;
    *header=malloc(v.n+1U);
    if(!*header){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    memcpy(*header,v.s,v.n);(*header)[v.n]=0;*length=v.n;ok=true;goto done;
invalid:
    vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili Cookie header");
done:
    vr_secret_compat_free(cookie,n);vr_secret_compat_free(sess,sn);vr_secret_compat_free(jct,jn);return ok;
}

static bool legacy_cookie_reader(void *context,const char *key,char **plain,size_t *n,vr_error *e){
    return read_secret(context,key,plain,n,e);
}
bool vr_bilibili_cookie_header(vr_db_pool *db,char **header,size_t *length,vr_error *e){
    vr_db_result *row=NULL;vr_json_document *record=NULL;vr_db_transaction *tx=NULL;
    size_t dbn=0;bool ok=false;*header=NULL;*length=0;
    if(!vr_db_transaction_begin(db,&tx,e))goto done;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb)::text",0,NULL,&row,e))goto done;
    const char *value=vr_db_result_value(row,0,0,&dbn);
    if(!value||!vr_json_parse(value,dbn,JSON_LIMIT,&record,e))goto done;
    vr_db_result_free(row);row=NULL;
    vr_db_transaction_rollback(tx);tx=NULL;
    ok=cookie_assemble(legacy_cookie_reader,record,header,length,e);
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);vr_json_document_free(record);
    return ok;
}
static bool projected_cookie_reader(void *context,const char *key,char **plain,size_t *n,vr_error *e){
    yyjson_val *v=yyjson_obj_get(context,key);
    const char *raw=yyjson_get_str(v);*plain=NULL;*n=0;
    if(!raw)return true; /* original missing/nonstring field */
    span bytes={raw,yyjson_get_len(v)};
    static const char prefix[]="dbplain:v1:";
    if(!trim(&bytes)||(bytes.n&&(bytes.n<sizeof(prefix)-1U||
       memcmp(bytes.s,prefix,sizeof(prefix)-1U)))){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"owned Bilibili credential storage not qualified");return false;
    }
    if(!vr_secret_compat_decode(raw,yyjson_get_len(v),plain,n,e))return false;
    if(*n>LIMIT||(*n&&(memchr(*plain,'\r',*n)||memchr(*plain,'\n',*n)))){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored translation token");return false;
    }
    return true;
}
/* Only consumes the fixed DB projection; caller owns source row/lease.
 * In-situ JSON copy is cleansed including yyjson padding on every branch.
 * No DB, key-file, provider or credential logging here. */
bool vr_bilibili_cookie_decode_owned_projection(const char *value,size_t n,char **header,size_t *length,vr_error *e){
    if(!header||!length)return false;
    *header=NULL;*length=0;
    if(!value||!n||n>JSON_LIMIT||memchr(value,0,n)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"owned Bilibili credential projection not qualified");return false;
    }
    size_t cap=n+YYJSON_PADDING_SIZE;
    char *raw=calloc(cap,1U);if(!raw){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return false;}
    memcpy(raw,value,n);
    yyjson_doc *doc=yyjson_read_opts(raw,n,YYJSON_READ_INSITU,NULL,NULL);
    yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
    bool ok=false;
    if(yyjson_is_obj(root))ok=cookie_assemble(projected_cookie_reader,root,header,length,e);
    else vr_error_set(e,VR_ERROR_UNAVAILABLE,"owned Bilibili credential projection not qualified");
    yyjson_doc_free(doc);vr_crypto_clear(raw,cap);free(raw);
    return ok;
}

static bool flags(vr_json_document *record,char **response,vr_error *e){
    char *cookie=NULL,*token=NULL;size_t n=0,m=0;
    bool sess=false,jct=false,ok=false;
    if(!read_secret(record,keys[0],&cookie,&n,e))goto done;
    span v={cookie?cookie:"",n};
    sess=cookie_part(v,"SESSDATA").n>0;
    jct=cookie_part(v,"bili_jct").n>0;
    if(!sess){
        if(!read_secret(record,keys[1],&token,&m,e))goto done;
        sess=m>0;vr_secret_compat_free(token,m);token=NULL;m=0;
    }
    if(!jct){
        if(!read_secret(record,keys[2],&token,&m,e))goto done;
        jct=m>0;
    }
    vr_json_document *out=NULL;size_t out_n=0;
    ok=vr_json_parse("{}",2,512,&out,e)&&vr_json_object_set_bool(out,"cookie_set",n>0,e)&&
       vr_json_object_set_bool(out,"sessdata_set",sess,e)&&vr_json_object_set_bool(out,"bili_jct_set",jct,e)&&
       vr_json_write(out,response,&out_n,e);
    vr_json_document_free(out);
done:
    vr_secret_compat_free(cookie,n);vr_secret_compat_free(token,m);return ok;
}
static bool update(vr_json_document *record,vr_json_document *input,vr_error *e){
    const char *text;size_t n;
    if(vr_json_object_string(input,fields[0],&text,&n)){
        char *cookie=malloc(n+1U);
        if(!cookie){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return false;}
        for(size_t i=0;i<n;i++)cookie[i]=text[i]=='\r'||text[i]=='\n'?' ':text[i];
        cookie[n]=0;span v={cookie,n};bool ok=trim(&v);
        if(ok&&v.n>=7U&&!strncasecmp(v.s,"cookie:",7U)){v.s+=7U;v.n-=7U;ok=trim(&v);}
        if(!ok||!valid(v)){vr_secret_compat_free(cookie,n);vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili Cookie header");return false;}
        if(v.n==0U){
            for(size_t i=0;i<3U&&ok;i++)ok=set_secret(record,keys[i],v,e);
        }else {
            ok=set_secret(record,keys[0],v,e);
            span sess=cookie_part(v,"SESSDATA"),jct=cookie_part(v,"bili_jct");
            if(ok&&sess.n)ok=set_secret(record,keys[1],sess,e);
            if(ok&&jct.n)ok=set_secret(record,keys[2],jct,e);
        }
        vr_secret_compat_free(cookie,n);
        if(!ok)return false;
    }
    for(size_t i=1;i<3U;i++)if(vr_json_object_string(input,fields[i],&text,&n)){
        span v={text,n};
        if(!trim(&v)||!valid(v)){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili secret");return false;}
        if(!set_secret(record,keys[i],v,e))return false;
    }
    return true;
}
/* Preserve the named account row and rotate the credential atomically. */
static bool named_alnum(unsigned char c) {
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
}

int vr_bilibili_named_account_save(vr_db_pool *db,const char *body,size_t length,
                                  char **response,vr_error *e) {
    static const char upsert[]=
        "WITH saved AS (INSERT INTO accounts(id,platform,name,secrets_encrypted,"
        " rotated_at,is_active,check_state,last_checked_at,last_check_message)"
        " VALUES(gen_random_uuid(),'bilibili'::platform,$1,$2,now(),true,'unchecked',NULL,NULL)"
        " ON CONFLICT(platform,name) DO UPDATE SET secrets_encrypted=EXCLUDED.secrets_encrypted,"
        " rotated_at=now(),is_active=true,check_state='unchecked',last_checked_at=NULL,last_check_message=NULL"
        " RETURNING id,name) SELECT jsonb_build_object('id',id,'name',name,'is_active',true,"
        " 'check_state','unchecked','cookie_set',true)::text FROM saved";
    vr_json_document *input=NULL;vr_db_result *row=NULL;vr_db_transaction *tx=NULL;
    char *cookie=NULL,*encoded=NULL;size_t cookie_n=0U,encoded_n=0U;
    const char *name=NULL,*raw=NULL;size_t name_n=0U,raw_n=0U;
    int status=500;
    if (!response || !e || !db) return 500;
    *response=NULL;vr_error_clear(e);
    if (length>JSON_LIMIT) return 413;
    if (!vr_json_parse(body?body:"",length,JSON_LIMIT,&input,e)) {
        status=e->code==VR_ERROR_OUT_OF_MEMORY?500:400;
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");goto done;
    }
    /* Object-only conservative hold; known duplicate fields rejected before
       business validation, unknown fields ignored exactly as Serde. */
    if (!vr_json_root_is_object(input) ||
        vr_json_object_key_count(input,"name")!=1U ||
        vr_json_object_key_count(input,"cookie")!=1U ||
        !vr_json_object_string(input,"name",&name,&name_n) ||
        !vr_json_object_string(input,"cookie",&raw,&raw_n)) {
        status=422;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid request body");goto done;
    }
    bool valid_name=name_n>=1U&&name_n<=64U;
    for (size_t i=0U;valid_name&&i<name_n;++i) {
        const unsigned char c=(unsigned char)name[i];
        valid_name=named_alnum(c)||(i>0U&&(c=='.'||c=='_'||c=='-'));
    }
    if (!valid_name) {
        status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,
            "Bilibili account name must contain 1-64 letters, digits, dot, underscore or hyphen");goto done;
    }
    cookie=malloc(raw_n+1U);if (!cookie) {vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    cookie_n=raw_n;
    for(size_t i=0;i<raw_n;++i) cookie[i]=(raw[i]=='\r'||raw[i]=='\n')?' ':raw[i];
    cookie[raw_n]='\0';
    span v={cookie,raw_n};bool okay=trim(&v);
    if(okay&&v.n>=7U&&!strncasecmp(v.s,"cookie:",7U)){v.s+=7U;v.n-=7U;okay=trim(&v);}
    if(!okay||!valid(v)||v.n>LIMIT-(sizeof(NAMED_COOKIE_PREFIX)-1U)){
        status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili Cookie header");goto done;
    }
    span sess=cookie_part(v,"SESSDATA"),csrf=cookie_part(v,"bili_jct");
    if(!sess.n||!csrf.n){
        status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,
            "Bilibili named account requires SESSDATA and bili_jct Cookies");goto done;
    }
    /* Original credential_values interprets special encoded prefixes. A
       submitted header is not a credential decoder request; retain these
       rare shapes as unqualified, never read a key or invoke decrypt here. */
    if((v.n>=5U&&!memcmp(v.s,"gAAAA",5U))||
       (v.n>=sizeof(NAMED_COOKIE_PREFIX)-1U&&
        !memcmp(v.s,NAMED_COOKIE_PREFIX,sizeof(NAMED_COOKIE_PREFIX)-1U))){
        status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili Cookie header");goto done;
    }
    okay=csrf.n>=12U&&csrf.n<=80U;
    for(size_t i=0U;okay&&i<csrf.n;++i) okay=named_alnum((unsigned char)csrf.s[i]);
    if(!okay){status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili CSRF token invalid");goto done;}
    /* The legacy storage format is plaintext with a prefix. Keep the
       encoded value inside the parameterized write and out of its receipt. */
    if(!vr_secret_compat_encode(v.s,v.n,&encoded,&encoded_n,e))goto done;
    if(!encoded||encoded_n!=v.n+sizeof(NAMED_COOKIE_PREFIX)-1U||
       memcmp(encoded,NAMED_COOKIE_PREFIX,sizeof(NAMED_COOKIE_PREFIX)-1U)) {
        vr_error_set(e,VR_ERROR_INTERNAL,"invalid encoded account credential");goto done;
    }
    if(!vr_db_transaction_begin(db,&tx,e))goto done;
    const char *const local_settings[]={
        "SET LOCAL statement_timeout='5s'",
        "SET LOCAL log_parameter_max_length=0",
        "SET LOCAL log_parameter_max_length_on_error=0"
    };
    for(size_t i=0U;i<sizeof(local_settings)/sizeof(local_settings[0]);++i){
        if(!vr_db_transaction_query(tx,local_settings[i],0,NULL,&row,e))goto done;
        vr_db_result_free(row);row=NULL;
    }
    if(!vr_db_transaction_query(tx,upsert,2,(const char *const[]){name,encoded},&row,e))goto done;
    if(vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=1U){
        vr_error_set(e,VR_ERROR_INTERNAL,"invalid named account receipt");goto done;
    }
    size_t n=0U;const char *receipt=vr_db_result_value(row,0,0,&n);
    if(!receipt||n>1024U){vr_error_set(e,VR_ERROR_INTERNAL,"invalid named account receipt");goto done;}
    *response=malloc(n+1U);if(!*response){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    memcpy(*response,receipt,n);(*response)[n]='\0';
    const bool committed=vr_db_transaction_commit(tx,e);
    tx=NULL;
    if(committed)status=200;
done:
    vr_db_result_free(row);
    if(tx)vr_db_transaction_rollback(tx);
    vr_json_document_free(input);
    vr_secret_compat_free(cookie,cookie_n);vr_secret_compat_free(encoded,encoded_n);
    if(status!=200){free(*response);*response=NULL;}
    return status;
}
int vr_bilibili_auth_settings(vr_db_pool *db,const char *body,size_t length,char **response,vr_error *e){
    vr_db_result *row=NULL;vr_db_transaction *tx=NULL;
    vr_json_document *input=NULL,*record=NULL;
    char *data=NULL;size_t n=0;int status=500;
    *response=NULL;
    if(body){
        if(!vr_json_parse(body,length,JSON_LIMIT,&input,e)){
            if(e->code==VR_ERROR_INVALID_ARGUMENT){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");status=400;}
            goto done;
        }
        vr_json_value root=vr_json_root_value(input);
        bool extra_tuple_values=false;
        if(vr_json_root_is_object(input)){
            /* Serde rejects repeated known fields even when the first value is null.
             * Unknown repeated fields are ignored. Count in linear time per key. */
            for(size_t k=0;k<3U;k++)
                if(vr_json_object_key_count(input,fields[k])>1U){status=422;goto done;}
        }else if(vr_json_value_is_array(input,root)&&vr_json_value_size(input,root)>=3U){
            /* The original derived Rust struct also accepts the exact positional tuple. */
            extra_tuple_values=vr_json_value_size(input,root)>3U;
            vr_json_document *mapped=NULL;char *mapped_text=NULL;size_t mapped_n=0;
            bool mapped_ok=vr_json_parse("{}",2,JSON_LIMIT,&mapped,e);
            for(size_t i=0;i<3U&&mapped_ok;i++)
                mapped_ok=vr_json_object_copy_value(mapped,fields[i],input,vr_json_array_get_value(input,root,i),e);
            if(mapped_ok)mapped_ok=vr_json_write(mapped,&mapped_text,&mapped_n,e);
            vr_json_document_free(mapped);
            if(mapped_ok){
                vr_json_document_free(input);input=NULL;
                mapped_ok=vr_json_parse(mapped_text,mapped_n,JSON_LIMIT,&input,e);
            }
            vr_secret_compat_free(mapped_text,mapped_n);
            if(!mapped_ok)goto done;
        }else{status=422;goto done;}
        for(size_t i=0;i<3U;i++){
            span v;
            if(vr_json_object_has(input,fields[i])&&!vr_json_object_is_null(input,fields[i])&&
               !vr_json_object_string(input,fields[i],&v.s,&v.n)){status=422;goto done;}
        }
        if(extra_tuple_values){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");status=400;goto done;}
        if(!vr_db_transaction_begin(db,&tx,e))goto done;
        if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:bilibili.auth',0))",0,NULL,&row,e))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('bilibili.auth','{}'::jsonb,1) ON CONFLICT(key) DO NOTHING",0,NULL,&row,e))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='bilibili.auth' FOR UPDATE",0,NULL,&row,e))goto done;
    }else if(!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb)::text",0,NULL,&row,e))goto done;
    const char *value=vr_db_result_value(row,0,0,&n);
    if(!value||!vr_json_parse(value,n,JSON_LIMIT,&record,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(body){
        if(!vr_json_root_is_object(record)){
            vr_json_document_free(record);record=NULL;
            if(!vr_json_parse("{}",2,JSON_LIMIT,&record,e))goto done;
        }
        if(!update(record,input,e)){status=e->code==VR_ERROR_INVALID_ARGUMENT?400:500;goto done;}
        if(!vr_json_write(record,&data,&n,e))goto done;
        vr_json_document_free(record);record=NULL;
        if(!vr_json_parse(data,n,JSON_LIMIT,&record,e))goto done;
    }
    if(!flags(record,response,e)){
        status=e->code==VR_ERROR_INVALID_ARGUMENT?400:e->code==VR_ERROR_UNAVAILABLE?502:500;goto done;
    }
    if(body){
        if(!vr_db_transaction_query(tx,"UPDATE app_settings SET value_json=$1::jsonb,version=version+1,updated_at=now() WHERE key='bilibili.auth'",1,(const char *const[]){data},&row,e))goto done;
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    }
    status=200;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    vr_json_document_free(input);vr_json_document_free(record);
    if(data)vr_secret_compat_free(data,n);
    if(status!=200){free(*response);*response=NULL;}
    return status;
}
