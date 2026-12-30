/* Source: sau_publish_native_v1::publish, normalize_meta, read_receipt,
 * enqueue, sau_worker_native_v1::enqueue, sau_login_native_v1::ensure_not_logging_in.
 * Native-only canonical social platform subset. No provider, file,
 * external HTTP or worker calls. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_direct_admission.h"
#include "videoroll/agent_verification.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucasemap.h>


typedef struct {
    char task[37],account[37],batch[37],platform[16];
    char *video_key,*video_type,*cover_key,*cover_type,*meta,*options;
} request;
static void clear(request *r){
    free(r->video_key);free(r->video_type);free(r->cover_key);free(r->cover_type);
    free(r->meta);free(r->options);memset(r,0,sizeof *r);
}
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==404?VR_ERROR_NOT_FOUND:status==409?VR_ERROR_CONFLICT:status==400?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
static bool valid_integer(const char *s,size_t n){
    bool neg=n&&s[0]=='-';size_t i=neg?1U:0U;uint64_t v=0,limit=neg?UINT64_C(9223372036854775808):UINT64_MAX;
    if(i==n||(neg&&n==2&&s[1]=='0'))return false;
    for(;i<n;i++){unsigned char c=(unsigned char)s[i];if(c<'0'||c>'9')return false;unsigned d=c-'0';if(v>(limit-d)/10U)return false;v=v*10U+d;}
    return true;
}
/* Raw lexical numbers are checked before normalization. Duplicate members
 * and embedded NUL are intentionally held instead of changing typed or
 * nested Value semantics. The bounded subset does not claim all serde JSON. */
static bool shape(yyjson_val *v,unsigned depth){
    if(!v||depth>64U)return false;
    if(yyjson_is_raw(v))return valid_integer(yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_str(v))return !memchr(yyjson_get_str(v),0,yyjson_get_len(v));
    if(yyjson_is_arr(v)){
        if(yyjson_arr_size(v)>1024U)return false;
        yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *x;
        while((x=yyjson_arr_iter_next(&it)))if(!shape(x,depth+1U))return false;
    }else if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>128U)return false;
        yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&it))){
            size_t n=yyjson_get_len(key);const char *s=yyjson_get_str(key);
            if(memchr(s,0,n))return false;
            yyjson_obj_iter rest=it;yyjson_val *other;
            while((other=yyjson_obj_iter_next(&rest)))if(yyjson_get_len(other)==n&&!memcmp(yyjson_get_str(other),s,n))return false;
            if(!shape(yyjson_obj_iter_get_val(key),depth+1U))return false;
        }
    }
    return true;
}
static bool uuid(yyjson_val *v,char out[37]){
    if(!yyjson_is_str(v))return false;
    unsigned char b[16];const char *s=yyjson_get_str(v);
    if(!vr_agent_uuid_parse(s,yyjson_get_len(v),b))return false;
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static char *text(yyjson_val *v){
    if(yyjson_is_str(v))return strndup(yyjson_get_str(v),yyjson_get_len(v));
    if(yyjson_is_raw(v))return strndup(yyjson_get_raw(v),yyjson_get_len(v));
    return strdup("");
}
static char *trim(const char *s,size_t n){
    size_t start=0,len=0;if(!vr_management_trim_unicode_space(s,n,&start,&len))return NULL;
    return strndup(s+start,len);
}
typedef struct {char *tag[256],*lower[256];size_t n;} taglist;
static void tags_free(taglist *t){
    for(size_t i=0;i<t->n;i++){free(t->tag[i]);free(t->lower[i]);}
}
static char *lower_utf8(const char *text){
    size_t bytes=strlen(text);
    if(bytes>INT32_MAX)return NULL;
    UErrorCode err=U_ZERO_ERROR;
    UCaseMap *map=ucasemap_open("",0U,&err);
    if(U_FAILURE(err)){ucasemap_close(map);return NULL;}
    int32_t n=ucasemap_utf8ToLower(map,NULL,0,text,(int32_t)bytes,&err);
    if((U_FAILURE(err)&&err!=U_BUFFER_OVERFLOW_ERROR)||n<0||n==INT32_MAX){ucasemap_close(map);return NULL;}
    char *result=malloc((size_t)n+1U);
    err=U_ZERO_ERROR;
    if(result&&ucasemap_utf8ToLower(map,result,n+1,text,(int32_t)bytes,&err)!=n){free(result);result=NULL;}
    if(U_FAILURE(err)){free(result);result=NULL;}
    ucasemap_close(map);
    return result;
}
static bool ascii_equal(const char *a,const char *b){
    while(*a&&*b){
        unsigned char x=(unsigned char)*a++,y=(unsigned char)*b++;
        if(x>='A'&&x<='Z')x=(unsigned char)(x+32U);
        if(y>='A'&&y<='Z')y=(unsigned char)(y+32U);
        if(x!=y)return false;
    }
    return *a==*b;
}
static int tag_add(taglist *t,const char *raw,size_t n){
    char *s=trim(raw,n);if(!s)return 500;
    char *start=s;while(*start=='#')start++;
    if(!*start){free(s);return 200;}
    char *lower=lower_utf8(start);
    if(!lower){free(s);return 500;}
    for(size_t i=0;i<t->n;i++)if(!strcmp(t->lower[i],lower)){free(s);free(lower);return 200;}
    if(t->n==256U){free(s);free(lower);return 501;}
    memmove(s,start,strlen(start)+1);t->tag[t->n]=s;t->lower[t->n++]=lower;return 200;
}
/* Rust normalize_meta Douyin branch. Input is already valid UTF-8
 * and title/description have been trimmed. Author lines use LF (CRLF
 * is handled by the per-line trim), not generic Unicode line breaks. */
static int normalize_douyin(char **title,char **desc,taglist *tags){
    static const char *prefixes[]={"原作者：","原作者:","博主：","博主:","作者：","作者:","UP：","UP:"};
    static const char *separators[]={" - "," — "," – ","-","—","–"};
    char *author=NULL;
    const char *p=*desc;
    while(*p&&!author){
        const char *end=strchr(p,'\n');
        char *line=trim(p,end?(size_t)(end-p):strlen(p));
        if(!line)return 500;
        for(size_t i=0;i<sizeof(prefixes)/sizeof(*prefixes);i++){
            size_t n=strlen(prefixes[i]);
            if(strncmp(line,prefixes[i],n))continue;
            char *value=trim(line+n,strlen(line+n));
            if(!value){free(line);return 500;}
            if(*value){author=value;break;}
            free(value);
        }
        free(line);if(!end)break;p=end+1;
    }
    const char *marker="【熟肉】";size_t marker_len=strlen(marker);
    while(!strncmp(*title,marker,marker_len)){
        char *rest=trim(*title+marker_len,strlen(*title+marker_len));
        if(!rest){free(author);return 500;}
        free(*title);*title=rest;
    }
    if(!**title){
        char *fallback=strdup("未命名");
        if(!fallback){free(author);return 500;}
        free(*title);*title=fallback;
    }
    if(author){
        size_t n=strlen(*title),an=strlen(author);
        for(size_t i=0;i<sizeof(separators)/sizeof(*separators);i++){
            size_t sn=strlen(separators[i]);
            if(n<sn+an)continue;
            size_t cut=n-sn-an;const char *tail=*title+cut;
            /* split_at_checked rejects a continuation-byte boundary. */
            if(((unsigned char)*tail&0xc0U)==0x80U||memcmp(tail,separators[i],sn))continue;
            char *head=trim(*title,cut);
            if(!head){free(author);return 500;}
            if(!*head){free(head);continue;}
            const char *candidate=tail+sn;
            /* The separator cannot change case context because it ends in
             * a space or a dash. Compare lowercase at the same UTF-8 cut. */
            char *lhs=lower_utf8(candidate),*rhs=lower_utf8(author);
            if(!lhs||!rhs){free(lhs);free(rhs);free(head);free(author);return 500;}
            bool matches=!strcmp(lhs,rhs);free(lhs);free(rhs);
            if(matches){
                free(*title);*title=head;break;
            }
            free(head);
        }
    }
    const char *value=author?author:"未提供",*label="原作者：";
    size_t len=strlen(label)+strlen(value);
    char *out=malloc(len+1U);
    if(!out){free(author);return 500;}
    snprintf(out,len+1U,"%s%s",label,value);
    size_t i=0,scalars=0;
    while(i<len){
        unsigned char c=(unsigned char)out[i];
        if((c&0xc0U)!=0x80U){if(scalars==1000U)break;scalars++;}
        i++;
    }
    out[i]=0;
    char *trimmed=trim(out,i);free(out);free(author);
    if(!trimmed)return 500;
    free(*desc);*desc=trimmed;
    size_t kept=0;
    for(size_t k=0;k<tags->n;k++){
        if(ascii_equal(tags->tag[k],"videoroll")||kept==4U){free(tags->tag[k]);free(tags->lower[k]);}
        else {tags->tag[kept]=tags->tag[k];tags->lower[kept++]=tags->lower[k];}
    }
    tags->n=kept;
    return 200;
}
static int normalize(yyjson_val *meta,const char *platform,char **out,vr_error *e){
    if(!yyjson_is_obj(meta))return fail(e,400,"invalid input: meta must be a JSON object <=64 KiB");
    size_t len=0;char *encoded=yyjson_val_write(meta,0,&len);
    if(!encoded)return fail(e,500,"internal server error");
    if(len>65536U){free(encoded);return fail(e,400,"invalid input: meta must be a JSON object <=64 KiB");}
    free(encoded);
    char *raw=text(yyjson_obj_get(meta,"title"));char *title=raw?trim(raw,strlen(raw)):NULL;free(raw);
    if(!title)return fail(e,500,"internal server error");
    if(!*title){free(title);return fail(e,400,"invalid input: meta.title is required");}
    raw=text(yyjson_obj_get(meta,"desc"));
    if(raw&&!*raw){free(raw);raw=text(yyjson_obj_get(meta,"description"));}
    char *desc=raw?trim(raw,strlen(raw)):NULL;free(raw);
    taglist t={0};int status=500;yyjson_mut_doc *doc=NULL;
    if(!desc)goto done;
    yyjson_val *tags=yyjson_obj_get(meta,"tags");
    if(yyjson_is_arr(tags)){
        yyjson_arr_iter it=yyjson_arr_iter_with(tags);yyjson_val *v;
        while((v=yyjson_arr_iter_next(&it))){
            status=500;raw=text(v);if(!raw)goto done;
            status=tag_add(&t,raw,strlen(raw));free(raw);if(status!=200)goto done;
        }
    }else{
        raw=text(tags);if(!raw)goto done;
        size_t n=strlen(raw),start=0,i=0;
        while(i<n){
            size_t delim=raw[i]==','?1U:(i+3U<=n&&!memcmp(raw+i,"\xef\xbc\x8c",3U))?3U:0U;
            if(!delim){i++;continue;}
            status=tag_add(&t,raw+start,i-start);if(status!=200){free(raw);goto done;}
            i+=delim;start=i;
        }
        status=tag_add(&t,raw+start,n-start);free(raw);if(status!=200)goto done;
    }
    if(!strcmp(platform,"douyin")){status=normalize_douyin(&title,&desc,&t);if(status!=200)goto done;}
    if(!strcmp(platform,"xiaohongshu")&&t.n>10U){status=400;goto done;}
    status=500;doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL,*arr=doc?yyjson_mut_arr(doc):NULL;
    if(!obj||!arr||!yyjson_mut_obj_add_strcpy(doc,obj,"title",title)||!yyjson_mut_obj_add_strcpy(doc,obj,"desc",desc)||!yyjson_mut_obj_add_val(doc,obj,"tags",arr))goto done;
    for(size_t i=0;i<t.n;i++)if(!yyjson_mut_arr_add_strcpy(doc,arr,t.tag[i]))goto done;
    yyjson_mut_doc_set_root(doc,obj);*out=yyjson_mut_write(doc,0,NULL);if(*out)status=200;
done:
    yyjson_mut_doc_free(doc);tags_free(&t);free(title);free(desc);
    if(status==400)return fail(e,400,"invalid input: xiaohongshu accepts at most 10 tags");
    if(status!=200)return fail(e,status,status==501?(!strcmp(platform,"douyin")?"canonical SAU metadata subset exceeded":"canonical SAU tag subset exceeded"):"internal server error");
    return 200;
}
static int ref(yyjson_val *v,char **kind,char **key,vr_error *e){
    yyjson_val *k=yyjson_obj_get(v,"type"),*p=yyjson_obj_get(v,"key");
    if(!yyjson_is_obj(v)||!yyjson_is_str(p)||(k&&!yyjson_is_str(k)))return fail(e,501,"canonical SAU typed media reference required");
    const char *s=k?yyjson_get_str(k):"storage";
    if(strcmp(s,"storage")&&strcmp(s,"s3"))return fail(e,400,"invalid input: unsupported media reference type");
    if(!vr_storage_key_valid(yyjson_get_str(p),yyjson_get_len(p)))return fail(e,400,"invalid input: invalid storage key");
    *kind=strdup(s);*key=strndup(yyjson_get_str(p),yyjson_get_len(p));
    if(!*kind||!*key)return fail(e,500,"internal server error");
    return 200;
}
static bool typed_ref(yyjson_val *v){
    if(!yyjson_is_obj(v))return false;
    yyjson_val *kind=yyjson_obj_get(v,"type");
    return yyjson_is_str(yyjson_obj_get(v,"key"))&&(!kind||yyjson_is_str(kind));
}
static int parse(const char *path,const char *json,size_t len,bool enabled,bool http,request *r,vr_error *e){
    if(!json||!len)return fail(e,http?400:501,http?"Failed to parse the request body as JSON":"canonical SAU request budget exceeded");
    if(len>131072U)return fail(e,http?413:501,http?"Failed to buffer the request body: length limit exceeded":"canonical SAU request budget exceeded");
    yyjson_doc *d=yyjson_read(json,len,YYJSON_READ_NUMBER_AS_RAW);yyjson_val *v=d?yyjson_doc_get_root(d):NULL;
    int status=501;const char *detail="canonical SAU typed JSON subset required";
    if(!d&&http){status=400;detail="Failed to parse the request body as JSON";goto done;}
    if(!yyjson_is_obj(v)||!shape(v,0))goto done;
    yyjson_val *p=yyjson_obj_get(v,"platform"),*retry=yyjson_obj_get(v,"force_retry"),*batch=yyjson_obj_get(v,"batch_id"),*meta=yyjson_obj_get(v,"meta");
    /* Axum decodes every typed field before the handler's semantic
     * platform and force_retry checks. Unqualified extractor errors hold501. */
    yyjson_val *cover=yyjson_obj_get(v,"cover"),*video=yyjson_obj_get(v,"video");
    if(!yyjson_is_str(p)||!uuid(yyjson_obj_get(v,"task_id"),r->task)||!uuid(yyjson_obj_get(v,"account_id"),r->account)||
       (retry&&!yyjson_is_bool(retry))||!meta||!typed_ref(video)||
       (cover&&!yyjson_is_null(cover)&&!typed_ref(cover))||
       (batch&&!yyjson_is_null(batch)&&!uuid(batch,r->batch))){
        if(http){status=422;detail="Failed to deserialize the JSON body into the target type";}goto done;
    }
    if(strcmp(path,"xiaohongshu")&&strcmp(path,"kuaishou")&&strcmp(path,"douyin")){
        char *canonical=trim(path,strlen(path));
        if(!canonical){status=500;detail="internal server error";goto done;}
        bool recognized=ascii_equal(canonical,"xiaohongshu")||ascii_equal(canonical,"kuaishou")||ascii_equal(canonical,"douyin");
        free(canonical);status=recognized?501:400;detail=recognized?"canonical SAU path/platform subset not qualified":"invalid input: publish platform mismatch";goto done;
    }
    if(strcmp(path,yyjson_get_str(p))){status=400;detail="invalid input: publish platform mismatch";goto done;}
    if(retry&&yyjson_get_bool(retry)){status=409;detail="conflict: unknown receipt requires independent reconciliation; force retry disabled";goto done;}
    if(!enabled){status=409;detail="conflict: SAU browser worker/outbox dispatch not explicitly enabled";goto done;}
    snprintf(r->platform,sizeof r->platform,"%s",path);
    status=ref(video,&r->video_type,&r->video_key,e);if(status!=200)goto owned_error;
    if(cover&&!yyjson_is_null(cover)){status=ref(cover,&r->cover_type,&r->cover_key,e);if(status!=200)goto owned_error;}
    status=normalize(meta,path,&r->meta,e);if(status!=200)goto owned_error;
    yyjson_val *options=yyjson_obj_get(v,"platform_options");
    size_t n=0;r->options=options?yyjson_val_write(options,0,&n):strdup("{}");
    if(!r->options){status=500;detail="internal server error";goto done;}
    if(options&&(!yyjson_is_obj(options)||n>16384U)){status=400;detail="invalid input: platform_options must be a JSON object <=16 KiB";goto done;}
    status=200;
done:
    if(status!=200)fail(e,status,detail);
owned_error:
    yyjson_doc_free(d);return status;
}
static bool uuid4(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static bool col(vr_db_result *r,size_t i,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,0,i,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *err){bool ok=vr_db_transaction_query(tx,sql,n,p,r,err);return ok;}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool row,vr_error *err){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=query(tx,sql,n,p,&r,err)&&(!row||(vr_db_result_affected_rows(r,&changed)&&changed==1));vr_db_result_free(r);return ok;
}
static bool pred(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool *v,vr_error *err){
    vr_db_result *r=NULL;bool ok=query(tx,sql,n,p,&r,err)&&vr_db_result_rows(r)==1&&(col(r,0,"t")||col(r,0,"f"));
    if(ok)*v=col(r,0,"t");
    vr_db_result_free(r);return ok;
}

/* PostgreSQL JSONB text can exceed serde_json::Value's default depth
 * or f64 range even though PostgreSQL accepts it. Check complete response
 * before receipt serialization/commit, after admission/repair as Rust
 * does. The transaction rolls back if decoding is unsafe. */
static int receipt_value(yyjson_val *v,unsigned depth){
    if(yyjson_is_raw(v)){
        size_t n=yyjson_get_len(v);const char *s=yyjson_get_raw(v);
        if(valid_integer(s,n))return 200;
        /* PostgreSQL numeric::text expands 1e309 to 310 decimal digits.
         * Anything with >=310 integral digits and no exponent is surely
         * beyond finite f64. Near extrema/fractions hold501 instead. */
        size_t i=(n&&s[0]=='-')?1U:0U,start=i;
        while(i<n&&s[i]>='0'&&s[i]<='9')i++;
        if(i-start>=310U&&(i==n||s[i]=='.'))return 500;
        return 501;
    }
    int status=200;
    if(yyjson_is_arr(v)||yyjson_is_obj(v)){
        if(depth>=128U)return 500;
        if(yyjson_is_arr(v)){
            yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *item;
            while((item=yyjson_arr_iter_next(&it))){
                int rc=receipt_value(item,depth+1U);if(rc==500)return rc;if(rc!=200)status=rc;
            }
        }else{
            yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *key;
            while((key=yyjson_obj_iter_next(&it))){
                int rc=receipt_value(yyjson_obj_iter_get_val(key),depth+1U);if(rc==500)return rc;if(rc!=200)status=rc;
            }
        }
    }
    return status;
}
/* Full JSONB decoding precedes Rust keys validation. Scope does not
 * invent or normalize target keys, including historical account strings. */
static unsigned batch_targets(vr_db_transaction *tx,const request *q,vr_error *e,const char **detail){
    const char *p[]={q->batch,q->task};
    vr_db_result *r=NULL;yyjson_doc *doc=NULL;unsigned status=500;
    char keys[64][513],wanted[64];size_t count=0,n=0;bool found=false;
    if(!query(tx,"SELECT expected_targets IS NULL,CASE WHEN octet_length(expected_targets::text)<=131072 THEN expected_targets::text END FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",2,p,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=400;*detail="invalid input: publish batch does not belong to this task";goto done;}
    if(col(r,0,"t"))goto done;
    const char *raw=vr_db_result_value(r,0,1,&n);
    if(!raw){status=501;*detail="SAU expected targets exceed canonical budget";goto done;}
    doc=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc){status=501;*detail="SAU expected targets parse not qualified";goto done;}
    yyjson_val *root=yyjson_doc_get_root(doc);
    int rc=receipt_value(root,1U);
    if(rc!=200){status=(unsigned)rc;if(rc==501)*detail="SAU target numeric decode not qualified";goto done;}
    if(!yyjson_is_arr(root)){status=409;*detail="conflict: publish batch expected_targets must be a list";goto done;}
    if(yyjson_arr_size(root)<1U||yyjson_arr_size(root)>64U){status=409;*detail="conflict: publish batch target count outside 1..64";goto done;}
    snprintf(wanted,sizeof(wanted),"%s:%s",q->platform,q->account);
    yyjson_arr_iter it=yyjson_arr_iter_with(root);yyjson_val *item;
    while((item=yyjson_arr_iter_next(&it))){
        yyjson_val *pv=yyjson_obj_get(item,"platform"),*av=yyjson_obj_get(item,"account_id"),*kv=yyjson_obj_get(item,"key");
        const char *platform=yyjson_is_str(pv)?yyjson_get_str(pv):"";
        if(strcmp(platform,"bilibili")&&strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou")){
            status=409;*detail="conflict: invalid original publish target platform";goto done;
        }
        const char *account=yyjson_is_str(av)&&yyjson_get_len(av)?yyjson_get_str(av):"default";
        size_t plen=strlen(platform),alen=strlen(account);
        if(plen+alen+1U>512U){status=501;*detail="SAU target key exceeds canonical budget";goto done;}
        memcpy(keys[count],platform,plen);
        keys[count][plen]=':';
        memcpy(keys[count]+plen+1U,account,alen+1U);
        if(yyjson_is_str(kv)&&yyjson_get_len(kv)&&strcmp(yyjson_get_str(kv),keys[count])){
            status=409;*detail="conflict: publish target key does not match its platform/account";goto done;
        }
        for(size_t i=0;i<count;i++)if(!strcmp(keys[i],keys[count])){
            status=409;*detail="conflict: duplicate publish target in batch";goto done;
        }
        if(!strcmp(wanted,keys[count]))found=true;
        count++;
    }
    if(!found){status=400;*detail="invalid input: publish target is not part of this batch";goto done;}
    status=200;
done:yyjson_doc_free(doc);vr_db_result_free(r);return status;
}
static unsigned receipt(vr_db_transaction *tx,const char *job,char **body,vr_error *e,const char **detail){
    const char *p[]={job};vr_db_result *r=NULL;size_t n=0;unsigned status=500;yyjson_doc *doc=NULL;
    if(!query(tx,"SELECT response_json IS NULL,CASE WHEN octet_length(response_json::text)<=131072 THEN response_json::text END FROM publish_jobs WHERE id=$1::uuid",1,p,&r,e)||vr_db_result_rows(r)!=1)goto done;
    if(!col(r,0,"t")){
        const char *raw=vr_db_result_value(r,0,1,&n);
        if(!raw){status=501;*detail="historical SAU response exceeds canonical receipt budget";goto done;}
        doc=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);
        if(!doc){status=501;*detail="historical SAU response parse not qualified";goto done;}
        int rc=receipt_value(yyjson_doc_get_root(doc),1U);
        if(rc!=200){status=(unsigned)rc;if(rc==501)*detail="historical SAU numeric receipt not qualified";goto done;}
    }
    vr_db_result_free(r);r=NULL;
    if(!query(tx,"SELECT CASE WHEN octet_length(v::text)<=262144 THEN v::text END FROM (SELECT jsonb_build_object('job_id',id,'platform',platform::text,'state',state::text,'external_id',external_id,'external_url',external_url,'response',response_json) AS v FROM publish_jobs WHERE id=$1::uuid) receipt",1,p,&r,e)||vr_db_result_rows(r)!=1)goto done;
    const char *s=vr_db_result_value(r,0,0,&n);
    if(!s){status=501;*detail="historical SAU receipt exceeds canonical budget";goto done;}
    *body=strndup(s,n);if(*body)status=200;
done:yyjson_doc_free(doc);vr_db_result_free(r);return status;
}
static unsigned enqueue(vr_db_transaction *tx,const char *job,vr_error *e,const char **detail){
    char key[64],event[37],op[37];vr_db_result *r=NULL;size_t n=0;
    bool found=false;unsigned status=500;char *actual=NULL;
    snprintf(key,sizeof(key),"publish-job:%s",job);
    if(!uuid4(event)||!uuid4(op))goto done;
    const char *p[]={job,key};
    if(!query(tx,"UPDATE publish_jobs SET operation_key=COALESCE(NULLIF(operation_key,''),$2) WHERE id=$1::uuid RETURNING CASE WHEN octet_length(operation_key)<=4096 THEN operation_key END",2,p,&r,e)||vr_db_result_rows(r)!=1)goto done;
    const char *s=vr_db_result_value(r,0,0,&n);if(!s){status=501;*detail="historical SAU operation key exceeds canonical budget";goto done;}if(!(actual=strndup(s,n)))goto done;
    const char *ev[]={event,job,actual};
    if(!command(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) SELECT $1::uuid,'publish.dispatch','publish_job',$2::text,'social_publisher.process_job',jsonb_build_object('args',jsonb_build_array($2::text),'queue','social_publish'),$3::text,'native_pending' WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$3::text)",3,ev,false,e))goto done;
    const char *keyp[]={actual};
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$1 AND status IN('native_pending','native_running','native_completed'))",1,keyp,&found,e))goto done;
    if(!found){status=409;*detail="conflict: legacy SAU dispatch exists; drain or reconcile it before native cutover";goto done;}
    const char *oq[]={op,actual,job};
    if(!command(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES($1::uuid,$2,'rust-sau-publish','pending',jsonb_build_object('job_id',$3::uuid)) ON CONFLICT(operation_key) DO NOTHING",3,oq,false,e))goto done;
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key=$1 AND runtime_engine='rust-sau-publish')",1,keyp,&found,e))goto done;
    if(!found){status=409;*detail="conflict: legacy operation owns SAU dispatch";goto done;}
    status=200;
done: free(actual);vr_db_result_free(r);return status;
}
static int admit(vr_db_pool *db,const request *q,char **body,vr_error *e){
    char job[37];vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool found=false,published=false,repair=false;char *name=NULL;
    unsigned status=500;const char *detail="internal server error";
    const char *p[]={q->task};
    if(!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,e)||!command(tx,"SET LOCAL lock_timeout='3000ms'",0,NULL,false,e))goto done;
    if(!query(tx,"SELECT status::text,runtime_owner,source_license::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,p,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=404;detail="resource not found: task not found";goto done;}
    if(!col(r,1,"rust")||col(r,2,"unknown")){status=409;detail="conflict: native SAU publication requires a Rust-owned licensed task";goto done;}
    published=col(r,0,"published");bool canceled=col(r,0,"canceled");
    vr_db_result_free(r);r=NULL;
    if(q->batch[0]){status=batch_targets(tx,q,e,&detail);if(status!=200)goto done;status=500;}
    const char *ap[]={q->account};
    if(!query(tx,"SELECT platform::text,is_active,check_state,CASE WHEN octet_length(name)<=4096 THEN name END FROM accounts WHERE id=$1::uuid FOR UPDATE",1,ap,&r,e))goto done;
    if(!vr_db_result_rows(r)||!col(r,0,q->platform)||!col(r,1,"t")){status=400;detail="invalid input: active account for platform not found";goto done;}
    if(!col(r,2,"valid")){status=400;detail="invalid input: social account must be validated before publishing";goto done;}
    size_t n=0;const char *v=vr_db_result_value(r,0,3,&n);if(!v){status=501;detail="SAU account name exceeds canonical budget";goto done;}if(!(name=strndup(v,n)))goto done;
    vr_db_result_free(r);r=NULL;
    const char *login[]={q->platform,name};
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN('pending','processing') AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)",2,login,&found,e))goto done;
    if(found){status=409;detail="conflict: account is busy; wait for browser login";goto done;}
    const char *prior[]={q->task,q->account,q->platform,q->batch[0]?q->batch:NULL};
    if(!query(tx,"SELECT id::text,state::text,CASE WHEN started_at IS NULL THEN 'null' WHEN NOT isfinite(started_at) THEN 'invalid' WHEN EXTRACT(YEAR FROM started_at) BETWEEN 1 AND 9999 THEN 'finite' ELSE 'held' END,CASE WHEN lease_until IS NULL THEN 'null' WHEN NOT isfinite(lease_until) THEN 'invalid' WHEN EXTRACT(YEAR FROM lease_until) BETWEEN 1 AND 9999 THEN 'finite' ELSE 'held' END,batch_id::text FROM publish_jobs WHERE task_id=$1::uuid AND platform::text=$3 AND account_id=$2::uuid AND state::text IN('submitting','submitted','unknown','published') ORDER BY CASE WHEN $4::uuid IS NULL OR batch_id IS NOT DISTINCT FROM $4::uuid THEN 0 ELSE 1 END,created_at DESC,id DESC LIMIT 1 FOR UPDATE",4,prior,&r,e))goto done;
    if(vr_db_result_rows(r)){
        size_t m=0;const char *s=vr_db_result_value(r,0,0,&m);if(!s||m!=36)goto done;memcpy(job,s,36);job[36]=0;
        char original[37];memcpy(original,job,sizeof(original));
        if(q->batch[0]){
            size_t bn=0;const char *existing=vr_db_result_value(r,0,4,&bn);
            if(existing&&bn!=36U)goto done;
            if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&found,e))goto done;
            if(!col(r,4,q->batch)){
                if(found){status=409;detail="conflict: mixed publication receipt cannot be rebound";goto done;}
                if(col(r,1,"submitted")||col(r,1,"published")){
                    if(!uuid4(job))goto done;
                    const char *copy[]={job,q->batch,original};
                    if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,cover_key,meta_json,state,external_id,external_url,bvid,aid,response_json,started_at,finished_at) SELECT $1::uuid,task_id,$2::uuid,platform,account_id,bili_account_id,cover_key,meta_json || jsonb_build_object('reused_from_job_id',id::text),state,external_id,external_url,bvid,aid,response_json,started_at,finished_at FROM publish_jobs WHERE id=$3::uuid",3,copy,true,e))goto done;
                }else if(!existing){
                    const char *bind[]={original,q->batch};
                    if(!command(tx,"UPDATE publish_jobs SET batch_id=$2::uuid,updated_at=now() WHERE id=$1::uuid",2,bind,true,e))goto done;
                }else{status=409;detail="conflict: prior batch has unresolved submission; reconcile before publishing";goto done;}
            }
        }
        /* Original lazily decodes chrono started_at for submitting,
         * then lease_until only when started_at is NULL. Infinity is
         * out of chrono range; other unusual dates held conservatively. */
        if(col(r,1,"submitting")){
            if(col(r,2,"invalid")||(col(r,2,"null")&&col(r,3,"invalid"))){status=500;goto done;}
            if(col(r,2,"held")||(col(r,2,"null")&&col(r,3,"held"))){status=501;detail="historical SAU timestamp not qualified";goto done;}
            repair=col(r,2,"null")&&col(r,3,"null");
        }
        vr_db_result_free(r);r=NULL;
        if(repair){status=enqueue(tx,original,e,&detail);if(status!=200)goto done;status=500;}
    }else{
        vr_db_result_free(r);r=NULL;
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&found,e))goto done;
        if(found){status=409;detail="conflict: mixed batch owns all admission; use publish_all";goto done;}
        if(canceled){status=409;detail="conflict: canceled task cannot be submitted";goto done;}
        const char *vp[]={q->task,q->video_key};
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text IN('video_raw','video_final','video_dubbed'))",2,vp,&found,e))goto done;
        if(!found){status=400;detail="invalid input: video asset does not belong to task";goto done;}
        if(q->cover_key){
            const char *cp[]={q->task,q->cover_key};
            if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text='cover_image')",2,cp,&found,e))goto done;
            if(!found){status=400;detail="invalid input: cover asset does not belong to task";goto done;}
        }
        if(!uuid4(job))goto done;
        const char *pj[]={job,q->task,q->account,q->video_type,q->video_key,q->cover_type,q->cover_key,q->meta,q->options,name,q->batch[0]?q->batch:NULL};
        if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,cover_key,meta_json,state) SELECT $1::uuid,$2::uuid,$11::uuid,platform,id,$7::text,jsonb_build_object('platform',platform,'account_id',id,'account_name',$10::text,'video',jsonb_build_object('type',$4::text,'key',$5::text),'cover',CASE WHEN $7::text IS NULL THEN NULL ELSE jsonb_build_object('type',$6::text,'key',$7::text) END,'meta',$8::jsonb,'platform_options',$9::jsonb),'submitting' FROM accounts WHERE id=$3::uuid",11,pj,true,e))goto done;
        status=enqueue(tx,job,e,&detail);if(status!=200)goto done;status=500;
        if(!q->batch[0]&&!published&&!command(tx,"UPDATE tasks SET status='publishing',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",1,p,true,e))goto done;
    }
    status=receipt(tx,job,body,e,&detail);if(status!=200)goto done;status=500;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);free(name);
    if(status!=200){free(*body);*body=NULL;return fail(e,(int)status,detail);}
    return 200;
}
int vr_sau_direct_admission(vr_db_pool *db,const char *path,const char *json,size_t len,char **response,vr_error *e){
    if(!response||!db||!path)return fail(e,500,"internal server error");
    *response=NULL;request q={0};int status=parse(path,json,len,true,false,&q,e);
    if(status==200)status=admit(db,&q,response,e);
    clear(&q);return status;
}

unsigned vr_sau_direct_http(vr_db_pool *db,bool enabled,const char *platform,
        const char *json,size_t len,const atomic_bool *canceled,char **body,bool *plain){
    if(!body||!plain||!db)return 500U;
    *body=NULL;*plain=false;
    request q={0};vr_error error={0};
    unsigned status=(unsigned)parse(platform?platform:"",json,len,enabled,true,&q,&error);
    if(status==200U){
        if(canceled&&atomic_load(canceled))status=(unsigned)fail(&error,503,"service temporarily unavailable");
        else status=(unsigned)admit(db,&q,body,&error);
    }
    clear(&q);
    if(status==200U)return status;
    *plain=(status==400U||status==413U||status==422U)&&!strncmp(error.message,"Failed to ",10U);
    if(*plain){*body=strdup(error.message);return *body?status:500U;}
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    if(obj&&yyjson_mut_obj_add_strcpy(doc,obj,"detail",error.message)){
        yyjson_mut_doc_set_root(doc,obj);*body=yyjson_mut_write(doc,0,NULL);
    }
    yyjson_mut_doc_free(doc);
    return *body?status:500U;
}

int vr_sau_normalize_meta_prepared(const char *platform,const char *json,size_t n,char **metadata,vr_error *e){
    if(!metadata)return fail(e,500,"internal server error");
    *metadata=NULL;
    if(!platform||(strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou")))
        return fail(e,400,"invalid input: unsupported SAU publish platform");
    if(!json||!n||n>65536U)return fail(e,400,"invalid input: meta must be a JSON object <=64 KiB");
    yyjson_doc *d=yyjson_read(json,n,YYJSON_READ_NUMBER_AS_RAW);yyjson_val *v=d?yyjson_doc_get_root(d):NULL;
    int status=v&&shape(v,0)?normalize(v,platform,metadata,e):fail(e,501,"canonical SAU metadata subset not qualified");
    yyjson_doc_free(d);return status;
}
