#if defined(VR_WITH_UNQUALIFIED_MODEL_INVENTORY) && VR_WITH_UNQUALIFIED_MODEL_INVENTORY == 1
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/config.h"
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
        if (!S_ISDIR(st.st_mode) || (whisper && entry->d_name[0]=='.') ||
            !strncmp(entry->d_name, ".videoroll-model-", 17U)) continue;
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
        selected=vr_config_embedding_model_root();length=strlen(selected);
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
/* B190 independent existing-root operator read. The active inventory
 * functions above deliberately remain source-identical. No registration
 * or authority constructor; hard false even with all macros enabled. */
static bool inventory_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_MODEL_INVENTORY) && VR_WITH_UNQUALIFIED_MODEL_INVENTORY == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
#include "videoroll/model_fs_owner.h"
#include "model_download_settings_private.h"
#include <linux/openat2.h>
#include <sys/syscall.h>
static unsigned char inventory_marker;
struct vr_inventory_owner {
    const unsigned char *marker;
    vr_inventory_kind kind;
    vr_db_pool *db;pthread_mutex_t *lane;
    const char *approved_root;
    bool immutable_config_epoch;
    vr_model_fs_root_proof root;
};
struct vr_inventory_retained {
    vr_model_fs_owner *owner;
    int root_fd;
    struct stat root_stamp;bool root_stamped;
    char *approved_root;
};
typedef struct {
    vr_inventory_retained *ticket;const atomic_bool *cancel;
    int64_t deadline;size_t entries;bool uncertain;
} owned_scan;
static int inventory_open(int parent,const char *name,uint64_t flags){
#ifdef SYS_openat2
    struct open_how h={.flags=flags,.resolve=RESOLVE_BENEATH|RESOLVE_NO_XDEV|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    return (int)syscall(SYS_openat2,parent,name,&h,sizeof(h));
#else
    (void)parent;(void)name;(void)flags;errno=ENOSYS;return -1;
#endif
}
static bool inventory_close(owned_scan *s,int fd){
    /* Linux close consumes a valid descriptor even if it reports an
     * error. Never retry a possibly reused descriptor. */
    if(close(fd)==0)return true;s->uncertain=true;return false;
}
static bool inventory_closedir(owned_scan *s,DIR *dir){
    if(!closedir(dir))return true;s->uncertain=true;return false;
}
static bool inventory_stamp(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool inventory_ready(owned_scan *s){
    if(s->uncertain||!md_cfg_live(s->deadline,s->cancel))return false;
    vr_model_fs_result rc=vr_model_fs_verify_root_fd(s->ticket->owner,s->ticket->root_fd);
    if(rc==VR_MODEL_FS_OK)return true;
    if(rc==VR_MODEL_FS_UNCERTAIN)s->uncertain=true;
    return false;
}
static int64_t inventory_now_ms(void){
    struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now))return -1;
    return (int64_t)now.tv_sec*1000+now.tv_nsec/1000000;
}
static bool inventory_visit(owned_scan *s){
    if(s->entries>=MODEL_MAX_ENTRIES)return false;
    ++s->entries;return inventory_ready(s);
}
static bool inventory_named(owned_scan *s,int parent,const char *leaf,int fd,const struct stat *original,bool directory){
    if(!inventory_ready(s))return false;
    struct stat held,named;
    int check=inventory_open(parent,leaf,O_PATH|O_NOFOLLOW|O_CLOEXEC|(directory?O_DIRECTORY:0));
    bool okay=check>=0&&!fstat(fd,&held)&&!fstat(check,&named)&&
        inventory_stamp(original,&held)&&inventory_stamp(original,&named);
    if(check>=0&&!inventory_close(s,check))okay=false;
    if(!okay)s->uncertain=true;
    return okay;
}
static bool inventory_tree(owned_scan *s,int fd,unsigned depth,uint64_t *total){
    if(depth>MODEL_MAX_DEPTH||!inventory_ready(s))return false;
    struct stat before,after;if(fstat(fd,&before)||!S_ISDIR(before.st_mode)){s->uncertain=true;return false;}
    int dupfd=fcntl(fd,F_DUPFD_CLOEXEC,0);if(dupfd<0)return false;
    DIR *dir=fdopendir(dupfd);if(!dir){(void)inventory_close(s,dupfd);return false;}
    bool okay=true;
    while(okay){
        if(!inventory_ready(s)){okay=false;break;}
        errno=0;struct dirent *entry=readdir(dir);
        if(!entry){okay=errno==0;break;}
        if(dot(entry->d_name))continue;
        if(!inventory_visit(s)){okay=false;break;}
        struct stat st;if(fstatat(fd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)){s->uncertain=true;okay=false;break;}
        bool regular=S_ISREG(st.st_mode),directory=S_ISDIR(st.st_mode);
        if(!regular&&!directory)continue; /* no traversal of symlinks or special files */
        int child=inventory_open(fd,entry->d_name,(directory?O_RDONLY|O_DIRECTORY:O_PATH)|O_NOFOLLOW|O_CLOEXEC);
        if(child<0){okay=false;break;} /* cross-mount or changed path held */
        okay=inventory_named(s,fd,entry->d_name,child,&st,directory);
        if(okay&&regular){if(st.st_size<0)okay=false;else add_bytes(total,(uint64_t)st.st_size);}
        else if(okay)okay=inventory_tree(s,child,depth+1U,total);
        if(okay)okay=inventory_named(s,fd,entry->d_name,child,&st,directory);
        if(!inventory_close(s,child))okay=false;
    }
    if(!inventory_closedir(s,dir))okay=false;
    if(okay&&(fstat(fd,&after)||!inventory_stamp(&before,&after))){s->uncertain=true;okay=false;}
    return okay&&inventory_ready(s);
}
static int inventory_sealed(owned_scan *s,const char *root,bool whisper,char **out,vr_error *e){
    int fd=s->ticket->root_fd;
    if(!inventory_ready(s))return 501;
    struct stat before,after;if(fstat(fd,&before)){s->uncertain=true;return 501;}
    int dupfd=fcntl(fd,F_DUPFD_CLOEXEC,0);if(dupfd<0)return 500;
    DIR *dir=fdopendir(dupfd);if(!dir){(void)inventory_close(s,dupfd);return 500;}
    UErrorCode icu_status=U_ZERO_ERROR;UCaseMap *cm=whisper?NULL:ucasemap_open("root",0,&icu_status);
    model *rows=calloc(MODEL_MAX_ROWS,sizeof(*rows));size_t count=0;int status=500;
    if(!rows||U_FAILURE(icu_status))goto done;
    for(;;){
        if(!inventory_ready(s)){status=501;break;}
        errno=0;struct dirent *entry=readdir(dir);
        if(!entry){status=errno?501:200;break;}
        if(dot(entry->d_name))continue;
        if(!inventory_visit(s)){status=501;break;}
        struct stat st;if(fstatat(fd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)){s->uncertain=true;status=501;break;}
        if(!S_ISDIR(st.st_mode))continue;
        /* A crashed writer's reserved tree is not an ordinary model. Do
         * not silently filter it into a successful partial inventory. */
        if(!strncmp(entry->d_name,".vr-model-",10U)){status=501;break;}
        if((whisper&&entry->d_name[0]=='.')||!strncmp(entry->d_name,".videoroll-model-",17U))continue;
        if(count>=MODEL_MAX_ROWS){status=501;break;}
        model *m=&rows[count];m->order=count++;
        m->name=lossy(entry->d_name);m->path=display_path(root,entry->d_name);
        m->key=m->name?(whisper?strdup(m->name):lower(cm,m->name)):NULL;
        if(!m->name||!m->path||!m->key)break;
        int child=inventory_open(fd,entry->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if(child<0){status=501;break;}
        bool okay=inventory_named(s,fd,entry->d_name,child,&st,true)&&inventory_tree(s,child,1U,&m->bytes);
        if(okay)okay=inventory_named(s,fd,entry->d_name,child,&st,true);
        if(!inventory_close(s,child))okay=false;
        if(!okay){status=501;break;}
    }
    if(status==200){
        if(fstat(fd,&after)||!inventory_stamp(&before,&after)){s->uncertain=true;status=501;}
        else if(!inventory_ready(s)||!encode_models(rows,count,out,e))status=501;
    }
done:
    for(size_t i=0;i<count;++i){free(rows[i].name);free(rows[i].path);free(rows[i].key);}
    free(rows);if(cm)ucasemap_close(cm);
    if(!inventory_closedir(s,dir))status=501;
    return status;
}
static bool inventory_drop(vr_inventory_retained *t,bool complete){
    if(vr_model_fs_root_path_matches(t->owner,t->approved_root,true)!=VR_MODEL_FS_OK)return false;
    if(t->root_fd>=0){
        struct stat now;int flags=fcntl(t->root_fd,F_GETFL);
        if(!t->root_stamped||flags<0||(flags&O_PATH)||(flags&O_ACCMODE)!=O_RDONLY||fstat(t->root_fd,&now)||
           now.st_dev!=t->root_stamp.st_dev||now.st_ino!=t->root_stamp.st_ino||!S_ISDIR(now.st_mode)||
           (complete&&!inventory_stamp(&t->root_stamp,&now))||
           vr_model_fs_verify_root_fd(t->owner,t->root_fd)!=VR_MODEL_FS_OK)return false;
        int fd=t->root_fd;t->root_fd=-1;if(close(fd))return false;
    }
    return vr_model_fs_release(&t->owner)==VR_MODEL_FS_OK;
}
#endif
bool vr_inventory_owner_ready(const vr_inventory_owner *o,vr_inventory_kind k,vr_db_pool *db,pthread_mutex_t *lane){
    if(!inventory_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_MODEL_INVENTORY) && VR_WITH_UNQUALIFIED_MODEL_INVENTORY == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
    return o&&o->marker==&inventory_marker&&o->kind==k&&o->db==db&&o->lane==lane&&
        o->approved_root&&strnlen(o->approved_root,4097U)<=4096U&&o->immutable_config_epoch&&o->root.exclusive_all_writers_and_active_model_users;
#else
    (void)o;(void)k;(void)db;(void)lane;return false;
#endif
}
void vr_model_inventory_execute(vr_inventory_kind k,vr_db_pool *db,pthread_mutex_t *lane,const vr_inventory_owner *o,
    const char *body,size_t length,int64_t deadline,const atomic_bool *cancel,vr_inventory_result *r){
    if(!r||r->status||r->body||r->retained||r->ownership_uncertain)return;
    *r=(vr_inventory_result){.status=501};
    if(!vr_inventory_owner_ready(o,k,db,lane))return;
#if defined(VR_WITH_UNQUALIFIED_MODEL_INVENTORY) && VR_WITH_UNQUALIFIED_MODEL_INVENTORY == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
    if(!md_cfg_live(deadline,cancel))return;
    bool whisper=k==VR_INVENTORY_WHISPER_GET;
    if(!whisper&&k!=VR_INVENTORY_EMBEDDING_GET&&k!=VR_INVENTORY_EMBEDDING_POST)return;
    char *supplied=NULL,*configured=NULL,*selected=NULL;size_t supplied_n=0;
    if(k==VR_INVENTORY_EMBEDDING_POST){
        int rc=vr_subtitle_embedding_dir_request(body,length,&supplied,&supplied_n,&r->body);
        if(rc!=200){r->status=(unsigned)rc;r->plain=rc==400||rc==422;goto done;}
    }else if(length)goto done;
    if(whisper){
        const char *env=getenv("SUBTITLE_WHISPER_MODEL_DIR");
        if(!env)env="/models/whisper";
        size_t n=strnlen(env,4097U);if(!n||n>4096U)goto done;
        selected=strndup(env,n);
    }else{
        /* Rust view trims stored root, but supplied nonblank path keeps
         * its original bytes. Resolve config even if supplied is nonblank. */
        md_cfg_result rc=md_cfg_project(db,lane,true,deadline,cancel,&configured);
        if(rc!=MD_CFG_OK){if(rc==MD_CFG_UNCERTAIN)r->ownership_uncertain=true;goto done;}
        size_t at=0,n=0;
        if(!vr_management_trim_unicode_space(configured,strlen(configured),&at,&n))goto done;
        if(vr_subtitle_embedding_root_select(configured+at,n,supplied,supplied_n,&selected)!=200)goto done;
    }
    if(!selected||selected[0]!='/'||!selected[1]||strnlen(selected,4097U)>4096U||
       strcmp(selected,o->approved_root)||!md_cfg_live(deadline,cancel))goto done;
    /* B144's existing-root preprovisioned cooperative lock is stricter
     * than Rust ordinary read. Missing root/gate/lock is intentionally held. */
    vr_inventory_retained *t=calloc(1,sizeof(*t));if(!t){r->status=500;goto done;}
    t->root_fd=-1;t->approved_root=selected;selected=NULL;
    vr_model_fs_result entered=vr_model_fs_acquire(&o->root,"inventory",true,deadline,cancel,&t->owner);
    if(entered!=VR_MODEL_FS_OK){
        if(t->owner||entered==VR_MODEL_FS_UNCERTAIN){vr_model_fs_retain_uncertain(t->owner);r->retained=t;t=NULL;r->ownership_uncertain=true;}
        else if(entered==VR_MODEL_FS_BUSY)r->status=503;
        goto cleanup;
    }
    bool uncertain=false;int status=501;vr_error error={0};
    vr_model_fs_result proof=vr_model_fs_root_path_matches(t->owner,t->approved_root,false);
    if(proof==VR_MODEL_FS_OK)proof=vr_model_fs_root_dup(t->owner,&t->root_fd);
    if(proof==VR_MODEL_FS_OK){
        if(fstat(t->root_fd,&t->root_stamp)||!S_ISDIR(t->root_stamp.st_mode))uncertain=true;
        else t->root_stamped=true;
        int64_t now=inventory_now_ms();
        if(!uncertain&&now>=0&&now<deadline){
            owned_scan s={.ticket=t,.cancel=cancel,.deadline=deadline<now+10000?deadline:now+10000};
            status=inventory_sealed(&s,t->approved_root,whisper,&r->body,&error);
            uncertain=s.uncertain;
        }
    }else if(proof==VR_MODEL_FS_UNCERTAIN)uncertain=true;
    if(uncertain||!inventory_drop(t,status==200)){
        vr_model_fs_retain_uncertain(t->owner);r->retained=t;t=NULL;r->ownership_uncertain=true;status=501;
    }
    if(status==200&&(!md_cfg_live(deadline,cancel)||!r->body))status=501;
    if(status!=200){free(r->body);r->body=NULL;}
    r->status=(unsigned)status;
cleanup:
    if(t){free(t->approved_root);free(t);}
done:
    free(supplied);free(configured);free(selected);
#else
    (void)body;(void)length;(void)deadline;(void)cancel;
#endif
}
