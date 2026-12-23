#include "videoroll/egress_fetch_response.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INPUT_CAP (5U*1024U*1024U)
static int digit(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;return -1;}
static unsigned char *hex(yyjson_val *v,size_t *n){
    if(!yyjson_is_str(v))return NULL;
    size_t len=yyjson_get_len(v);if(len%2U)return NULL;
    const char *s=yyjson_get_str(v);unsigned char *p=malloc(len/2U+1U);if(!p)return NULL;
    for(size_t i=0;i<len;i+=2U){int a=digit(s[i]),b=digit(s[i+1U]);if(a<0||b<0){free(p);return NULL;}p[i/2U]=(unsigned char)(a*16+b);}
    *n=len/2U;return p;
}
int main(void){
    char *raw=malloc(INPUT_CAP+1U);if(!raw)return 2;
    size_t n=fread(raw,1,INPUT_CAP+1U,stdin);
    yyjson_doc *d=n<=INPUT_CAP?yyjson_read(raw,n,0):NULL;free(raw);
    if(!d)return 2;
    yyjson_val *root=yyjson_doc_get_root(d),*h=yyjson_obj_get(root,"headers"),*chunks=yyjson_obj_get(root,"chunks");
    yyjson_val *url=yyjson_obj_get(root,"url");
    size_t count=yyjson_arr_size(h),i,max;yyjson_val *v;
    vr_egress_response_field *fields=calloc(count?count:1U,sizeof(*fields));
    vr_egress_response_body b={0};char *out=NULL;int rc=2;
    if(!fields||!yyjson_is_arr(h)||!yyjson_is_arr(chunks)||!yyjson_is_str(url)||
       !vr_egress_response_body_init(&b,yyjson_get_uint(yyjson_obj_get(root,"limit"))))goto done;
    yyjson_arr_foreach(h,i,max,v){
        yyjson_val *name=yyjson_arr_get(v,0),*value=yyjson_arr_get(v,1);
        if(!yyjson_is_str(name))goto done;
        size_t len;unsigned char *bytes=hex(value,&len);if(!bytes)goto done;
        fields[i]=(vr_egress_response_field){yyjson_get_str(name),yyjson_get_len(name),bytes,len};
    }
    yyjson_arr_foreach(chunks,i,max,v){
        size_t len;unsigned char *bytes=hex(v,&len);if(!bytes)goto done;
        bool ok=vr_egress_response_body_append(&b,bytes,len);free(bytes);if(!ok)goto done;
    }
    vr_egress_fetch_error e;
    if(vr_egress_response_project((unsigned)yyjson_get_uint(yyjson_obj_get(root,"code")),yyjson_get_str(url),yyjson_get_len(url),
        fields,count,(unsigned)yyjson_get_uint(yyjson_obj_get(root,"hop")),(unsigned)yyjson_get_uint(yyjson_obj_get(root,"redirects")),&b,&out,&e))puts(out);
    else printf("{\"status\":%u,\"detail\":\"%s\"}\n",e.status,e.detail);
    rc=0;
done:
    if(fields)for(size_t j=0;j<count;++j)free((void*)fields[j].value);
    free(fields);free(out);vr_egress_response_body_clear(&b);yyjson_doc_free(d);return rc;
}
