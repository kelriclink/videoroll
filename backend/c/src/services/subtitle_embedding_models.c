#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdio.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#define MODEL_JSON_MAX (4U*1024U*1024U)
#define MODEL_MAX_ENTRIES 100000U
#define MODEL_MAX_DEPTH 64U
#define MODEL_MAX_ROWS 4096U
typedef struct {
    const atomic_bool *cancelled;
    struct timespec deadline;
    size_t visited;
} scan;
typedef struct {char *name,*path,*key;uint64_t bytes;size_t order;} model;
typedef struct {char *data;size_t length,capacity;} buffer;

static bool active(const scan *s) {
    struct timespec now;
    return (!s->cancelled || !atomic_load(s->cancelled)) &&
        clock_gettime(CLOCK_MONOTONIC,&now)==0 &&
        (now.tv_sec<s->deadline.tv_sec ||
         (now.tv_sec==s->deadline.tv_sec && now.tv_nsec<=s->deadline.tv_nsec));
}
static bool visit(scan *s) {
    return ++s->visited<=MODEL_MAX_ENTRIES && active(s);
}
static bool dot(const char *s) {return !strcmp(s,".") || !strcmp(s,"..");}
static void add_bytes(uint64_t *total,uint64_t n) {
    *total=UINT64_MAX-*total<n?UINT64_MAX:*total+n;
}
/* Original Rust DirEntry.metadata uses symlink metadata on Unix.
 * Preserve nested directory/read errors as zero or skip, but never follow
 * a replaced symlink. Safety budget/cancellation must not look like a
 * successful partial inventory. The fd is owned by this function. */
static bool dir_bytes(scan *s,int fd,unsigned depth,uint64_t *total) {
    if (depth>MODEL_MAX_DEPTH || !active(s)) {close(fd);return false;}
    DIR *dir=fdopendir(fd);
    if (!dir) {close(fd);return true;}
    bool okay=true;
    while (okay) {
        errno=0;
        struct dirent *entry=readdir(dir);
        if (!entry) {okay=active(s);break;}
        if (dot(entry->d_name)) continue;
        if (!visit(s)) {okay=false;break;}
        struct stat st;
        if (fstatat(dirfd(dir),entry->d_name,&st,AT_SYMLINK_NOFOLLOW)!=0) continue;
        if (S_ISREG(st.st_mode) && st.st_size>=0) add_bytes(total,(uint64_t)st.st_size);
        else if (S_ISDIR(st.st_mode)) {
            int child=openat(dirfd(dir),entry->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            if (child>=0) okay=dir_bytes(s,child,depth+1,total);
        }
    }
    closedir(dir);return okay;
}
/* Kernel filenames may contain invalid UTF-8. Output lossy display text,
 * but perform every access using the original raw name and held directory. */
static char *lossy(const char *raw) {
    size_t n=strlen(raw);
    if (n>INT32_MAX || n>(SIZE_MAX-1U)/3U) return NULL;
    char *out=malloc(n*3+1);
    if (!out) return NULL;
    size_t len=0;
    for (int32_t i=0;i<(int32_t)n;) {
        int32_t start=i;UChar32 cp;
        U8_NEXT((const uint8_t *)raw,i,(int32_t)n,cp);
        if (cp<0) {memcpy(out+len,"\xef\xbf\xbd",3);len+=3;}
        else {size_t bytes=(size_t)(i-start);memcpy(out+len,raw+start,bytes);len+=bytes;}
    }
    out[len]='\0';return out;
}
static char *lower(UCaseMap *cm,const char *name) {
    int32_t n=(int32_t)strlen(name);
    UErrorCode status=U_ZERO_ERROR;
    int32_t len=ucasemap_utf8ToLower(cm,NULL,0,name,n,&status);
    if (status!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return NULL;
    char *out=malloc((size_t)len+1);
    if (!out) return NULL;
    status=U_ZERO_ERROR;
    len=ucasemap_utf8ToLower(cm,out,len+1,name,n,&status);
    if (U_FAILURE(status)) {free(out);return NULL;}
    out[len]='\0';return out;
}
static char *display_path(const char *root,const char *child) {
    size_t rn=strlen(root),cn=strlen(child);
    if (rn>SIZE_MAX-cn-2) return NULL;
    char *raw=malloc(rn+cn+2);
    if (!raw) return NULL;
    memcpy(raw,root,rn);
    if (rn && root[rn-1]!='/') raw[rn++]='/';
    memcpy(raw+rn,child,cn+1);
    char *out=lossy(raw);free(raw);return out;
}
static int compare_models(const void *a,const void *b) {
    const model *x=a,*y=b;
    int cmp=strcmp(x->key,y->key);
    if (cmp) return cmp;
    /* Rust stable sort preserves enumeration for equal lowercase keys. */
    return x->order<y->order?-1:x->order>y->order?1:0;
}
static bool append(buffer *b,const char *s,size_t n) {
    if (n>MODEL_JSON_MAX-b->length) return false;
    size_t need=b->length+n+1;
    if (need>b->capacity) {
        size_t cap=b->capacity?b->capacity:256;
        while (cap<need) {
            if (cap>MODEL_JSON_MAX/2U) {cap=MODEL_JSON_MAX+1U;break;}
            cap*=2;
        }
        char *next=realloc(b->data,cap);
        if (!next) return false;
        b->data=next;b->capacity=cap;
    }
    memcpy(b->data+b->length,s,n);b->length+=n;b->data[b->length]='\0';return true;
}
static bool encode_models(model *rows,size_t count,char **response,vr_error *e) {
    qsort(rows,count,sizeof(*rows),compare_models);
    buffer out={0};
    bool okay=append(&out,"[",1);
    for (size_t i=0;okay && i<count;i++) {
        vr_json_document *d=NULL;char *json=NULL;size_t n;
        okay=(!i || append(&out,",",1)) && vr_json_parse("{}",2,MODEL_JSON_MAX,&d,e) &&
            vr_json_object_set_string(d,"name",rows[i].name,strlen(rows[i].name),e) &&
            vr_json_object_set_string(d,"path",rows[i].path,strlen(rows[i].path),e) &&
            vr_json_object_set_u64(d,"size_bytes",rows[i].bytes,e) &&
            vr_json_write(d,&json,&n,e) && append(&out,json,n);
        free(json);vr_json_document_free(d);
    }
    if (okay) okay=append(&out,"]",1);
    if (okay) *response=out.data; else free(out.data);
    return okay;
}
/* Rust create_dir_all permits an empty path, follows already-configured
 * parent paths, and accepts concurrent mkdir if the component is a directory.
 * Native mkdir applies process umask; never chmod, truncate, or remove. */
static bool ensure_dir(const char *path) {
    if (mkdir(path,0777)==0) return true;
    struct stat st;
    return errno==EEXIST && stat(path,&st)==0 && S_ISDIR(st.st_mode);
}
static int ensure_root(scan *s,const char *root) {
    if (!*root) return 200;
    /* An already-existing directory needs no mkdir calls. A missing path
     * requires each parent prefix, with cancellation between syscalls. */
    struct stat st;
    if (stat(root,&st)==0) return S_ISDIR(st.st_mode)?200:500;
    if (strlen(root)>4096U) return 503;
    char *path=strdup(root);
    if (!path) return 500;
    int status=200;
    for (size_t i=1;path[i];i++) {
        if (path[i]!='/' || path[i-1]=='/') continue;
        if (!active(s)) {status=503;break;}
        path[i]='\0';
        bool okay=ensure_dir(path);
        path[i]='/';
        if (!okay) {status=500;break;}
    }
    if (status==200) status=!active(s)?503:ensure_dir(path)?200:500;
    free(path);return status;
}
static int inventory(const char *root,bool whisper,const atomic_bool *cancelled,char **response,vr_error *e) {
    scan s={.cancelled=cancelled};
    if (clock_gettime(CLOCK_MONOTONIC,&s.deadline)!=0) return 500;
    s.deadline.tv_sec+=10;
    if (!active(&s)) return 503;
    struct stat st;
    if (whisper) {
        int status=ensure_root(&s,root);
        if (status!=200) return status;
    }
    /* Embedding root.exists() returns false for failed metadata; Whisper
     * always attempts read_dir after create_dir_all (empty path errors). */
    if (!whisper && stat(root,&st)!=0) {*response=strdup("[]");return *response?200:500;}
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return 500;
    DIR *dir=fdopendir(fd);
    if (!dir) {close(fd);return 500;}
    UErrorCode icu_status=U_ZERO_ERROR;
    UCaseMap *cm=whisper?NULL:ucasemap_open("root",0,&icu_status);
    model *rows=calloc(MODEL_MAX_ROWS,sizeof(*rows));
    size_t count=0;
    int status=500;
    if (!rows || U_FAILURE(icu_status)) goto done;
    for (;;) {
        errno=0;struct dirent *entry=readdir(dir);
        if (!entry) {
            if (errno || !active(&s)) {status=errno?500:503;break;}
            status=encode_models(rows,count,response,e)?200:503;break;
        }
        if (dot(entry->d_name)) continue;
        if (!visit(&s)) {status=503;break;}
        if (fstatat(dirfd(dir),entry->d_name,&st,AT_SYMLINK_NOFOLLOW)!=0) break;
        if (!S_ISDIR(st.st_mode) || (whisper && entry->d_name[0]=='.')) continue;
        if (count>=MODEL_MAX_ROWS) {status=503;break;}
        model *m=&rows[count];m->order=count++;
        m->name=lossy(entry->d_name);
        m->path=display_path(root,entry->d_name);
        m->key=m->name?(whisper?strdup(m->name):lower(cm,m->name)):NULL;
        if (!m->name || !m->path || !m->key) break;
        int child=openat(dirfd(dir),entry->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (child>=0 && !dir_bytes(&s,child,1,&m->bytes)) {status=503;break;}
    }
done:
    for (size_t i=0;i<count;i++) {free(rows[i].name);free(rows[i].path);free(rows[i].key);}
    free(rows);if (cm) ucasemap_close(cm);closedir(dir);return status;
}
int vr_subtitle_embedding_root_select(const char *configured,size_t configured_len,
                                       const char *supplied,size_t supplied_len,char **root) {
    if(!root)return 500;
    *root=NULL;
    size_t start,trimmed;
    const char *selected=configured;size_t length=configured_len;
    if(supplied&&vr_management_trim_unicode_space(supplied,supplied_len,&start,&trimmed)&&trimmed){
        selected=supplied;length=supplied_len;
    }else if(!configured||!vr_management_trim_unicode_space(configured,configured_len,&start,&trimmed)||!trimmed){
        selected="/models/embeddings";length=strlen(selected);
    }
    /* Rust PathBuf::exists returns false for NUL in either selected
     * directory. Reject before any C string conversion or filesystem call. */
    if(memchr(selected,0,length))return 200;
    *root=strndup(selected,length);
    return *root?200:500;
}
static int embedding_inventory(vr_db_pool *db,pthread_mutex_t *config_lane,
                               const char *supplied,size_t supplied_len,
                               const atomic_bool *cancelled,char **response,vr_error *e) {
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_json_document *cfg=NULL;char *base=NULL,*root=NULL;
    *response=NULL;int status=500;size_t n;
    if (cancelled && atomic_load(cancelled)) return 503;
    /* Share the listener's single diagnostic DB lane with broker/runtime
     * queries. Two FS jobs may scan concurrently but must not occupy both
     * standalone DB connections while resolving model configuration. */
    if (!config_lane || pthread_mutex_lock(config_lane)!=0) return 500;
    bool lane_held=true;
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_transaction_begin(db,&tx,e) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,e)) goto done;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'null'::jsonb)::text",
                                 0,NULL,&r,e)) goto done;
    const char *raw=vr_db_result_value(r,0,0,&n);
    if (!raw || !vr_subtitle_translate_base_view_json(raw,n,&base,e) ||
        !vr_json_parse(base,strlen(base),MODEL_JSON_MAX,&cfg,e)) goto done;
    vr_db_result_free(r);r=NULL;
    vr_db_transaction_rollback(tx);tx=NULL;
    (void)pthread_mutex_unlock(config_lane);lane_held=false;
    const char *s=NULL;size_t len=0U;
    (void)vr_json_object_string(cfg,"rag_embedding_model_dir",&s,&len);
    status=vr_subtitle_embedding_root_select(s,len,supplied,supplied_len,&root);
    if(status==200) {
        if(root)status=inventory(root,false,cancelled,response,e);
        else {*response=strdup("[]");status=*response?200:500;}
    }
done:
    vr_db_result_free(r);if (tx) vr_db_transaction_rollback(tx);
    if (lane_held) (void)pthread_mutex_unlock(config_lane);
    vr_json_document_free(cfg);free(base);free(root);return status;
}

int vr_subtitle_embedding_models_read(vr_db_pool *db,pthread_mutex_t *config_lane,
                                       const atomic_bool *cancelled,char **response,vr_error *e) {
    return embedding_inventory(db,config_lane,NULL,0U,cancelled,response,e);
}
/* Axum Json<ModelDirRequest> uses typed serde deserialization, not
 * serde_json::Value. Unknown fields are IgnoredAny, including otherwise
 * unrepresentable finite/exponent number literals. Preserve grammar with
 * yyjson's raw-number flag, but do not interpret ignored numeric contents.
 * The existing body cap and filesystem/config/authorization lanes remain. */
static bool json_space(char c){return c==' '||c=='\t'||c=='\r'||c=='\n';}
static char *typed_location_error(const char *prefix,const char *detail,
                                  const char *body,size_t offset){
    size_t line=1U,column=0U;
    for(size_t i=0;i<offset;++i){
        if(body[i]=='\n'){++line;column=0U;}else ++column;
    }
    char text[256];
    int n=snprintf(text,sizeof(text),"%s: %s at line %zu column %zu",
                   prefix,detail,line,column);
    return n>=0&&(size_t)n<sizeof(text)?strdup(text):NULL;
}
static char *literal_root_error(const char *body,size_t length){
    const char *prefix="Failed to deserialize the JSON body into the target type";
    size_t first=0,last=length;
    while(first<last&&json_space(body[first]))++first;
    while(last>first&&json_space(body[last-1U]))--last;
    size_t n=last-first;
    const char *detail=NULL;
    if(n==4U&&!memcmp(body+first,"null",4U))
        detail="invalid type: null, expected struct ModelDirRequest";
    else if(n==4U&&!memcmp(body+first,"true",4U))
        detail="invalid type: boolean `true`, expected struct ModelDirRequest";
    else if(n==5U&&!memcmp(body+first,"false",5U))
        detail="invalid type: boolean `false`, expected struct ModelDirRequest";
    else if(n>=2U&&body[first]=='['&&body[last-1U]==']'){
        size_t pos=first+1U;
        while(pos<last-1U&&json_space(body[pos]))++pos;
        if(pos==last-1U)detail="invalid length 0, expected struct ModelDirRequest with 1 element";
    }
    return detail?typed_location_error(prefix,detail,body,last):NULL;
}
/* Position-only walk of already yyjson-validated syntax. No recursion,
 * new acceptance path, number interpretation, or caller data in errors. */
static void dir_skip_ws(const char *body,size_t n,size_t *p){
    while(*p<n&&json_space(body[*p]))++*p;
}
static bool dir_skip_string(const char *body,size_t n,size_t *p){
    if(*p>=n||body[*p]!='"')return false;
    ++*p;
    while(*p<n){
        char c=body[(*p)++];
        if(c=='"')return true;
        if(c=='\\'){
            if(*p>=n)return false;
            ++*p;
        }
    }
    return false;
}
static bool dir_skip_value(const char *body,size_t n,size_t *p){
    if(*p>=n)return false;
    if(body[*p]=='"')return dir_skip_string(body,n,p);
    if(body[*p]!='{'&&body[*p]!='['){
        size_t start=*p;
        while(*p<n&&!json_space(body[*p])&&body[*p]!=','&&body[*p]!=']'&&body[*p]!='}')++*p;
        return *p>start;
    }
    size_t depth=0U;
    while(*p<n){
        char c=body[*p];
        if(c=='"'){
            if(!dir_skip_string(body,n,p))return false;
            continue;
        }
        ++*p;
        if(c=='{'||c=='[')++depth;
        else if(c=='}'||c==']'){
            if(!depth)return false;
            if(--depth==0U)return true;
        }
    }
    return false;
}
static char *dir_field_type_error(const char *body,size_t n,size_t p,
                                  yyjson_val *v,bool array){
    const char *type=NULL;
    size_t offset=p;
    if(yyjson_is_bool(v)){
        bool yes=yyjson_get_bool(v);
        size_t width=yes?4U:5U;
        if(width>n-p)return NULL;
        offset+=width;
        type=yes?"boolean `true`":"boolean `false`";
    }else if(yyjson_is_obj(v))type="map";
    else if(yyjson_is_arr(v))type="sequence";
    else return NULL; /* Numeric and other unqualified errors unchanged. */
    char detail[112];
    int len=snprintf(detail,sizeof(detail),"%s: invalid type: %s, expected a string",
                     array?"[0]":"model_dir",type);
    if(len<0||(size_t)len>=sizeof(detail))return NULL;
    return typed_location_error("Failed to deserialize the JSON body into the target type",
                                detail,body,offset);
}
static char *qualified_dir_error(const char *body,size_t n,size_t p,yyjson_val *root){
    if(p>=n)return NULL;
    if(yyjson_is_arr(root)){
        if(body[p++]!='[')return NULL;
        dir_skip_ws(body,n,&p);
        return dir_field_type_error(body,n,p,yyjson_arr_get_first(root),true);
    }
    if(!yyjson_is_obj(root)||body[p++]!='{')return NULL;
    bool seen=false;
    size_t i,count;
    yyjson_val *key,*value;
    yyjson_obj_foreach(root,i,count,key,value){
        dir_skip_ws(body,n,&p);
        if(!dir_skip_string(body,n,&p))return NULL;
        bool known=yyjson_get_len(key)==9U&&!memcmp(yyjson_get_str(key),"model_dir",9U);
        if(known&&seen){
            dir_skip_ws(body,n,&p); /* serde end_map peeks colon before fixing duplicate position */
            return typed_location_error("Failed to deserialize the JSON body into the target type",
                                        "duplicate field `model_dir`",body,p);
        }
        dir_skip_ws(body,n,&p);
        if(p>=n||body[p++]!=':')return NULL;
        dir_skip_ws(body,n,&p);
        if(known){
            seen=true;
            if(!yyjson_is_null(value)&&!yyjson_is_str(value))
                return dir_field_type_error(body,n,p,value,false);
        }
        if(!dir_skip_value(body,n,&p))return NULL;
        dir_skip_ws(body,n,&p);
        if(i+1U<count&&(p>=n||body[p++]!=','))return NULL;
    }
    return NULL;
}
/* Pure parser, returns owned optional model_dir (including embedded NUL
 * bytes) and plain error text. Only a qualified valid body reaches storage. */
int vr_subtitle_embedding_dir_request(const char *body,size_t length,
                                      char **supplied,size_t *supplied_len,
                                      char **response){
    if(!supplied||!supplied_len||!response)return 500;
    *supplied=NULL;*supplied_len=0U;*response=NULL;
    if(!body&&length==0U)body="";
    if(!body||length>2U*1024U*1024U){
        *response=strdup("Failed to parse the request body as JSON");
        return *response?400:500;
    }
    size_t first=0U;
    while(first<length&&json_space(body[first]))++first;
    if(first==length){
        *response=typed_location_error("Failed to parse the request body as JSON",
            "EOF while parsing a value",body,length);
        return *response?400:500;
    }
    yyjson_doc *doc=yyjson_read(body,length,0U);
    bool raw=false;
    if(!doc){
        /* Only use raw-number fallback to admit a fully valid typed shape
         * where skipped values may contain numbers outside the f64 range.
         * Check a recognized numeric value's range separately below;
         * never let an overflow in model_dir become a valid string. */
        doc=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW);
        raw=true;
    }
    if(!doc){
        *response=strdup("Failed to parse the request body as JSON");
        return *response?400:500;
    }
    yyjson_val *root=yyjson_doc_get_root(doc),*field=NULL;
    bool valid=false,extra=false;
    if(yyjson_is_obj(root)){
        valid=true;
        size_t i,n;yyjson_val *key,*value;
        yyjson_obj_foreach(root,i,n,key,value){
            if(yyjson_get_len(key)!=9U||memcmp(yyjson_get_str(key),"model_dir",9U))continue;
            if(field){valid=false;break;}
            field=value;
        }
    }else if(yyjson_is_arr(root)&&yyjson_arr_size(root)>=1U){
        field=yyjson_arr_get_first(root);valid=true;extra=yyjson_arr_size(root)>1U;
    }
    if(valid&&field&&!yyjson_is_null(field)&&!yyjson_is_str(field))valid=false;
    int status;
    if(valid&&extra){
        /* ModelDirRequest's sequence visitor accepts one field, then
         * serde_json::Deserializer::end_seq consumes comma and points at
         * the first extra element. A valid yyjson sequence proves syntax. */
        size_t pos=first+1U;
        while(pos<length&&json_space(body[pos]))++pos;
        if(pos<length&&body[pos]=='"'){
            ++pos;
            while(pos<length){
                char c=body[pos++];
                if(c=='\\'&&pos<length){++pos;continue;}
                if(c=='"')break;
            }
        }else if(pos<=length&&length-pos>=4U)pos+=4U; /* null */
        while(pos<length&&json_space(body[pos]))++pos;
        if(pos<length&&body[pos]==',')++pos;
        while(pos<length&&json_space(body[pos]))++pos;
        *response=typed_location_error("Failed to parse the request body as JSON",
            "trailing characters",body,pos<length?pos+1U:pos);
        status=*response?400:500;
    }else if(valid){
        status=200;
        if(field&&yyjson_is_str(field)){
            *supplied_len=yyjson_get_len(field);
            *supplied=malloc(*supplied_len+1U);
            if(!*supplied)status=500;
            else {memcpy(*supplied,yyjson_get_str(field),*supplied_len);(*supplied)[*supplied_len]=0;}
        }
    }else if(raw&&(yyjson_is_raw(root)||yyjson_is_raw(field))){
        /* Only a recognized numeric value is subject to serde's f64
         * overflow check. A separate small DOM parse distinguishes it
         * from an ordinary integer beside an ignored large number. */
        yyjson_val *number=yyjson_is_raw(root)?root:field;
        yyjson_doc *typed_number=yyjson_read(yyjson_get_raw(number),yyjson_get_len(number),0U);
        *response=strdup(typed_number?"Failed to deserialize the JSON body into the target type"
            :"Failed to parse the request body as JSON");
        status=*response?(typed_number?422:400):500;
        yyjson_doc_free(typed_number);
    }else{
        *response=literal_root_error(body,length);
        if(!*response)*response=qualified_dir_error(body,length,first,root);
        if(!*response)*response=strdup("Failed to deserialize the JSON body into the target type");
        status=*response?422:500;
    }
    yyjson_doc_free(doc);return status;
}
int vr_subtitle_embedding_models_list(vr_db_pool *db,pthread_mutex_t *config_lane,
                                       const char *body,size_t length,const atomic_bool *cancelled,
                                       char **response,vr_error *e) {
    *response=NULL;
    if(cancelled&&atomic_load(cancelled))return 503;
    char *supplied=NULL;size_t supplied_len=0U;
    int status=vr_subtitle_embedding_dir_request(body,length,&supplied,&supplied_len,response);
    if(status==200)status=embedding_inventory(db,config_lane,supplied,supplied_len,cancelled,response,e);
    free(supplied);return status;
}
int vr_subtitle_whisper_models_read(const atomic_bool *cancelled,char **response,vr_error *e) {
    const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR");
    *response=NULL;
    return inventory(root?root:"/models/whisper",true,cancelled,response,e);
}
