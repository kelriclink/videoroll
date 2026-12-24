#include "videoroll/embedding_manifest_fixture.h"
#include "yyjson.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define INPUT_CAP (2U*1024U*1024U)
#define FIXTURE_FILES 4096U
#define FIXTURE_CHUNKS 65536U
#define PATH_CAP 4096U
#define SNAPSHOT_CAP UINT64_C(549755813888)
typedef struct {const char *s;size_t n;} span;
typedef struct {span path;bool declared;uint64_t size,actual;} entry;
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool depth(const char *s,size_t n){
    unsigned d=0;bool quote=false,esc=false;
    for(size_t i=0;i<n;++i){
        char c=s[i];
        if(quote){if(esc)esc=false;else if(c=='\\')esc=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++d>127U)return false;}
        else if(c=='}'||c==']'){if(d)--d;}
    }
    return true; /* yyjson qualifies syntax */
}
static bool same(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool unsigned_raw(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_raw(v))return false;
    const char *raw=yyjson_get_raw(v);size_t n=yyjson_get_len(v);
    if(!n||n>20U)return false;
    uint64_t x=0;
    for(size_t i=0;i<n;++i){
        if(raw[i]<'0'||raw[i]>'9')return false;
        unsigned digit=(unsigned)(raw[i]-'0');
        if(x>(UINT64_MAX-digit)/10U)return false;
        x=x*10U+digit;
    }
    *out=x;return true;
}
/* Typed struct decoding, not a Value map. Unknown fields ignored,
 * duplicate recognized fields invalid. Serde accepts positional arrays. */
static yyjson_val *siblings(yyjson_val *root){
    if(yyjson_is_arr(root))return yyjson_arr_size(root)==1U?yyjson_arr_get(root,0U):NULL;
    if(!yyjson_is_obj(root))return NULL;
    yyjson_val *found=NULL,*key,*value;size_t i,n;
    yyjson_obj_foreach(root,i,n,key,value){if(same(key,"siblings")){if(found)return NULL;found=value;}}
    return found;
}
static bool sibling(yyjson_val *v,entry *e){
    yyjson_val *path=NULL,*size=NULL;
    if(yyjson_is_arr(v)){
        size_t n=yyjson_arr_size(v);if(n<1U||n>2U)return false;
        path=yyjson_arr_get(v,0U);size=n==2U?yyjson_arr_get(v,1U):NULL;
    }else if(yyjson_is_obj(v)){
        yyjson_val *key,*value;size_t i,n;
        yyjson_obj_foreach(v,i,n,key,value){
            if(same(key,"rfilename")){if(path)return false;path=value;}
            else if(same(key,"size")){if(size)return false;size=value;}
        }
    }else return false;
    if(!yyjson_is_str(path))return false;
    e->path=(span){yyjson_get_str(path),yyjson_get_len(path)};
    if(size&&!yyjson_is_null(size)){
        if(!unsigned_raw(size,&e->size))return false;
        e->declared=true;
    }
    return true;
}
static bool path_valid(span path){
    if(!path.n||path.n>PATH_CAP||path.s[0]=='/'||path.s[path.n-1U]=='/'||memchr(path.s,'\\',path.n))return false;
    for(int32_t i=0;i<(int32_t)path.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)path.s,i,(int32_t)path.n,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return false;
    }
    size_t at=0;unsigned count=0;
    for(size_t i=0;i<=path.n;++i){
        if(i<path.n&&path.s[i]!='/')continue;
        size_t n=i-at;
        if(!n||++count>50U||(n==1U&&path.s[at]=='.')||
            (n==2U&&!memcmp(path.s+at,"..",2U)))return false;
        at=i+1U;
    }
    return true;
}
static int compare(span a,span b){
    size_t n=a.n<b.n?a.n:b.n;int c=memcmp(a.s,b.s,n);
    if(c)return c;
    return a.n<b.n?-1:a.n>b.n?1:0;
}
static size_t lower(entry *const *tree,size_t n,span key){
    size_t lo=0,hi=n;
    while(lo<hi){size_t mid=lo+(hi-lo)/2U;if(compare(tree[mid]->path,key)<0)lo=mid+1U;else hi=mid;}
    return lo;
}
static bool exact(entry *const *tree,size_t n,span key){
    size_t i=lower(tree,n,key);return i<n&&!compare(tree[i]->path,key);
}
/* Virtual fresh stage: no filesystem behavior claimed other than equal
 * and component-boundary file/parent conflicts under synthetic success. */
static bool create_new(entry **tree,size_t n,entry *e){
    span p=e->path;
    size_t i=lower(tree,n,p);
    if(i<n&&!compare(tree[i]->path,p))return false;
    for(size_t k=0;k<p.n;++k)if(p.s[k]=='/'&&exact(tree,n,(span){p.s,k}))return false;
    char prefix[PATH_CAP+1U];memcpy(prefix,p.s,p.n);prefix[p.n]='/';
    size_t child=lower(tree,n,(span){prefix,p.n+1U});
    if(child<n&&tree[child]->path.n>=p.n+1U&&!memcmp(tree[child]->path.s,prefix,p.n+1U))return false;
    memmove(tree+i+1U,tree+i,(n-i)*sizeof(*tree));tree[i]=e;return true;
}
static char *ledger(const entry *entries,size_t n,uint64_t total){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);if(!doc)return NULL;
    yyjson_mut_val *root=yyjson_mut_obj(doc);
    yyjson_mut_val *files=root?yyjson_mut_obj_add_arr(doc,root,"files"):NULL;
    bool okay=files&&yyjson_mut_obj_add_uint(doc,root,"size_bytes",total);
    for(size_t i=0;okay&&i<n;++i){
        yyjson_mut_val *row=yyjson_mut_obj(doc);
        okay=row&&yyjson_mut_obj_add_val(doc,row,"rfilename",yyjson_mut_strncpy(doc,entries[i].path.s,entries[i].path.n))&&
            yyjson_mut_obj_add_uint(doc,row,"size_bytes",entries[i].actual)&&yyjson_mut_arr_append(files,row);
    }
    char *out=NULL;
    if(okay){yyjson_mut_doc_set_root(doc,root);out=yyjson_mut_write(doc,0,NULL);}
    yyjson_mut_doc_free(doc);return out;
}
const char *vr_embedding_manifest_fixture(const char *manifest,size_t manifest_len,const char *chunks,size_t chunks_len,
    const atomic_bool *cancelled,char **response){
    if(!response)return "internal";
    *response=NULL;
    if(!active(cancelled))return "cancelled";
    if(!manifest||!chunks||manifest_len>INPUT_CAP||chunks_len>INPUT_CAP||
        !depth(manifest,manifest_len)||!depth(chunks,chunks_len))return "fixture_hold";
    yyjson_doc *doc=yyjson_read(manifest,manifest_len,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return "manifest_invalid";
    yyjson_doc *stream=NULL;entry *entries=NULL,**tree=NULL;
    const char *error="manifest_invalid";
    yyjson_val *rows=siblings(yyjson_doc_get_root(doc));
    if(!yyjson_is_arr(rows))goto done;
    size_t n=yyjson_arr_size(rows);
    if(n>FIXTURE_FILES){error="fixture_hold";goto done;}
    entries=calloc(n?n:1U,sizeof(*entries));tree=calloc(n?n:1U,sizeof(*tree));
    if(!entries||!tree){error="internal";goto done;}
    for(size_t i=0;i<n;++i){
        if(!active(cancelled)){error="cancelled";goto done;}
        if(!sibling(yyjson_arr_get(rows,i),&entries[i]))goto done;
    }
    stream=yyjson_read(chunks,chunks_len,YYJSON_READ_NUMBER_AS_RAW);
    yyjson_val *sequences=stream?yyjson_doc_get_root(stream):NULL;
    if(!yyjson_is_arr(sequences)||yyjson_arr_size(sequences)!=n){error="fixture_hold";goto done;}
    size_t num_chunks=0;
    uint64_t total=0;
    for(size_t i=0;i<n;++i){
        if(!active(cancelled)){error="cancelled";goto done;}
        entry *e=&entries[i];
        if(!path_valid(e->path)){error="path_invalid";goto done;}
        if(e->declared&&(e->size>UINT64_MAX-total||e->size+total>SNAPSHOT_CAP)){error="snapshot_limit";goto done;}
        /* Actual original sends response first; fixture assumes all
         * synthetic responses successful before virtual create_new. */
        if(!create_new(tree,i,e)){error="virtual_collision";goto done;}
        yyjson_val *sequence=yyjson_arr_get(sequences,i);
        if(!yyjson_is_arr(sequence)||yyjson_arr_size(sequence)>FIXTURE_CHUNKS-num_chunks){error="fixture_hold";goto done;}
        num_chunks+=yyjson_arr_size(sequence);
        uint64_t before=total;
        size_t j,num;yyjson_val *chunk;
        yyjson_arr_foreach(sequence,j,num,chunk){
            if(!active(cancelled)){error="cancelled";goto done;}
            uint64_t bytes;if(!unsigned_raw(chunk,&bytes)){error="fixture_hold";goto done;}
            if(bytes>UINT64_MAX-total){error="size_overflow";goto done;}
            total+=bytes;
            if(total>SNAPSHOT_CAP){error="snapshot_limit";goto done;}
        }
        e->actual=total-before;
    }
    if(!active(cancelled)){error="cancelled";goto done;}
    *response=ledger(entries,n,total);error=*response?NULL:"internal";
done:
    yyjson_doc_free(stream);yyjson_doc_free(doc);free(tree);free(entries);
    return error;
}
