#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_login_draft.h"
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
bool vr_sau_login_parse_draft(const char *raw,size_t n,char *name,size_t cap,size_t *len){
    if(!name||!cap||!len)return false;*name=0;*len=0;
    if(!raw||!n||n>2U*1024U*1024U)return false;
    size_t size=yyjson_read_max_memory_usage(n,0);
    void *pool=size&&size<=32U*1024U*1024U?malloc(size):NULL;yyjson_alc a;yyjson_doc *d=NULL;
    if(pool&&yyjson_alc_pool_init(&a,pool,size))d=yyjson_read_opts((char*)(void*)raw,n,0,&a,NULL);
    yyjson_val *root=d?yyjson_doc_get_root(d):NULL,*v=NULL;bool ok=yyjson_is_obj(root);
    if(ok){
        yyjson_obj_iter it=yyjson_obj_iter_with(root);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&it))){
            bool match=yyjson_get_len(key)==12U&&!memcmp(yyjson_get_str(key),"account_name",12U);
            if(match){if(v){ok=false;break;}v=yyjson_obj_iter_get_val(key);}
            else {ok=false;break;}
        }
    }
    if(ok&&yyjson_is_str(v)&&yyjson_get_len(v)<cap&&!memchr(yyjson_get_str(v),0,yyjson_get_len(v))){
        *len=yyjson_get_len(v);memcpy(name,yyjson_get_str(v),*len);name[*len]=0;
    }else ok=false;
    yyjson_doc_free(d);if(pool){vr_crypto_clear(pool,size);free(pool);}return ok;
}
