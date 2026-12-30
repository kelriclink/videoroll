#include "videoroll/egress_fetch_response.h"
#include "yyjson.h"
#include <openssl/evp.h>
#include <stdlib.h>
#include <string.h>
#define FIELD_MAX 256U
#define HEADER_MAX (128U*1024U)
typedef struct {char *name;char *value;size_t length;} merged;
static bool error(vr_egress_fetch_error *e,unsigned code,const char *detail){
    if(e)*e=(vr_egress_fetch_error){code,detail};
    return false;
}
static bool failed(vr_egress_fetch_error *e){return error(e,502,"egress fetch failed");}
static bool denied(vr_egress_fetch_error *e,const char *detail){return error(e,403,detail);}
bool vr_egress_response_body_init(vr_egress_response_body *b,size_t limit){
    if(!b)return false;
    memset(b,0,sizeof(*b));
    if(!limit||limit>2000000U)return false;
    b->bytes=malloc(limit);if(!b->bytes)return false;
    b->limit=limit;return true;
}
bool vr_egress_response_body_append(vr_egress_response_body *b,const unsigned char *bytes,size_t n){
    if(!b||!b->bytes||b->used>b->limit||(!bytes&&n))return false;
    if(b->truncated)return true;
    size_t remaining=b->limit-b->used;
    if(n>remaining){b->truncated=true;n=remaining;}
    if(n)memcpy(b->bytes+b->used,bytes,n);
    b->used+=n;return true;
}
void vr_egress_response_body_clear(vr_egress_response_body *b){
    if(b){free(b->bytes);memset(b,0,sizeof(*b));}
}
static unsigned char fold(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool token(unsigned char c){
    c=fold(c);return (c>='a'&&c<='z')||(c>='0'&&c<='9')||(c&&strchr("!#$%&'*+-.^_`|~",c));
}
static bool eq(const char *s,size_t n,const char *b){
    size_t len=strlen(b);if(n!=len)return false;
    for(size_t i=0;i<n;++i)if(fold((unsigned char)s[i])!=(unsigned char)b[i])return false;
    return true;
}
static bool visible(const vr_egress_response_field *f){
    if(!f)return false;
    for(size_t i=0;i<f->value_len;++i){unsigned char c=f->value[i];if((c<0x20U&&c!='\t')||c>=0x7fU)return false;}
    return true;
}
static bool content_type(const vr_egress_response_field *f){
    if(!visible(f))return false;
    const char *s=(const char*)f->value;size_t n=f->value_len;
    for(size_t i=0;i<n;++i)if(s[i]==';'){n=i;break;}
    while(n&&(*s==' '||*s=='\t')){++s;--n;}
    while(n&&(s[n-1U]==' '||s[n-1U]=='\t'))--n;
    return (n>=5U&&eq(s,5U,"text/"))||eq(s,n,"application/json")||
        (n>=5U&&eq(s+n-5U,5U,"+json"))||eq(s,n,"application/xml")||
        eq(s,n,"application/xhtml+xml")||(n>=4U&&eq(s+n-4U,4U,"+xml"));
}
static bool redirect(unsigned code){return code==301U||code==302U||code==303U||code==307U||code==308U;}
static bool valid_fields(const vr_egress_response_field *fields,size_t count){
    if(count>FIELD_MAX||(!fields&&count))return false;
    size_t total=0;
    for(size_t i=0;i<count;++i){
        const vr_egress_response_field *f=&fields[i];
        if(!f->name||!f->name_len||f->name_len>HEADER_MAX-total)return false;
        total+=f->name_len;
        if(!f->value||f->value_len>HEADER_MAX-total)return false;
        total+=f->value_len;
        for(size_t j=0;j<f->name_len;++j)if(!token((unsigned char)f->name[j]))return false;
        for(size_t j=0;j<f->value_len;++j){unsigned char c=f->value[j];if(c==0x7fU||(c<0x20U&&c!='\t'))return false;}
    }
    return true;
}
/* Original Latin-1 byte projection, independently repeated values joined
 * with comma+space, not UTF-8 decode or a wire header. */
static bool merge_value(merged *m,const vr_egress_response_field *f,bool repeat){
    size_t add=f->value_len*2U+(repeat?2U:0U);
    char *v=realloc(m->value,m->length+add+1U);if(!v)return false;
    m->value=v;size_t at=m->length;
    if(repeat){v[at++]=',';v[at++]=' ';}
    for(size_t i=0;i<f->value_len;++i){
        unsigned char c=f->value[i];if(c<0x80U)v[at++]=(char)c;
        else{v[at++]=(char)(0xc0U|(c>>6U));v[at++]=(char)(0x80U|(c&0x3fU));}
    }
    v[at]=0;m->length=at;return true;
}
static bool project_headers(yyjson_mut_doc *d,yyjson_mut_val *h,const vr_egress_response_field *fields,size_t count){
    merged list[FIELD_MAX]={0};size_t used=0;bool ok=false;
    for(size_t i=0;i<count;++i){
        const vr_egress_response_field *f=&fields[i];size_t j=0;
        for(;j<used;++j)if(eq(f->name,f->name_len,list[j].name))break;
        bool repeat=j<used;
        if(!repeat){
            list[j].name=malloc(f->name_len+1U);if(!list[j].name)goto done;
            for(size_t k=0;k<f->name_len;++k)list[j].name[k]=(char)fold((unsigned char)f->name[k]);
            list[j].name[f->name_len]=0;++used;
        }
        if(!merge_value(&list[j],f,repeat))goto done;
    }
    for(size_t i=0;i<used;++i){
        yyjson_mut_val *name=yyjson_mut_strcpy(d,list[i].name),*value=yyjson_mut_strncpy(d,list[i].value,list[i].length);
        if(!name||!value||!yyjson_mut_obj_add(h,name,value))goto done;
    }
    ok=true;
done:
    for(size_t i=0;i<used;++i){free(list[i].name);free(list[i].value);}
    return ok;
}
bool vr_egress_response_header_plan(unsigned code,const vr_egress_response_field *fields,size_t count,
    unsigned hop,unsigned max_redirects,vr_egress_headers_plan *plan,
    const vr_egress_response_field **location,vr_egress_fetch_error *e){
    if(!plan||!location)return failed(e);
    *plan=VR_EGRESS_HEADERS_BODY;*location=NULL;
    if(code<100U||code>999U||max_redirects>5U||hop>max_redirects||!valid_fields(fields,count))return failed(e);
    const vr_egress_response_field *mime=NULL;
    for(size_t i=0;i<count;++i){
        if(!mime&&eq(fields[i].name,fields[i].name_len,"content-type"))mime=&fields[i];
        if(!*location&&eq(fields[i].name,fields[i].name_len,"location"))*location=&fields[i];
    }
    bool proposed=redirect(code)&&visible(*location),empty=redirect(code)&&!proposed;
    if(proposed&&hop>=max_redirects)return denied(e,"egress redirect limit exceeded");
    if(!proposed&&!empty&&!content_type(mime))return denied(e,"egress response content type is not allowed");
    *plan=proposed?VR_EGRESS_HEADERS_REDIRECT:empty?VR_EGRESS_HEADERS_EMPTY:VR_EGRESS_HEADERS_BODY;
    if(!proposed)*location=NULL;
    if(e)*e=(vr_egress_fetch_error){200U,NULL};
    return true;
}
static bool response_project(bool bare,unsigned code,const char *url,size_t url_len,
    const vr_egress_response_field *fields,size_t count,unsigned hop,unsigned max_redirects,
    const vr_egress_response_body *body,char **out,vr_egress_fetch_error *e){
    if(!out)return failed(e);
    *out=NULL;
    if(!url||!url_len||url_len>4096U||
       !body||!body->bytes||!body->limit||body->limit>2000000U||body->used>body->limit)return failed(e);
    vr_egress_headers_plan plan;const vr_egress_response_field *location=NULL;
    if(!vr_egress_response_header_plan(code,fields,count,hop,max_redirects,&plan,&location,e))return false;
    bool proposed=plan==VR_EGRESS_HEADERS_REDIRECT,empty=plan==VR_EGRESS_HEADERS_EMPTY;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;
    if(!root){yyjson_mut_doc_free(d);return failed(e);}
    yyjson_mut_doc_set_root(d,root);bool ok=false;unsigned char *base64=NULL;
    if(proposed && !bare){
        ok=yyjson_mut_obj_add_uint(d,root,"status",0U)&&yyjson_mut_obj_add_strn(d,root,"location",(const char*)location->value,location->value_len);
    }else if(!proposed){
        yyjson_mut_val *r=bare?root:yyjson_mut_obj(d),*h=yyjson_mut_obj(d);
        size_t n=empty?0U:body->used,encoded=((n+2U)/3U)*4U;
        base64=malloc(encoded+1U);
        if(!base64||EVP_EncodeBlock(base64,body->bytes,(int)n)!=(int)encoded)goto done;
        ok=r&&h&&(bare||(yyjson_mut_obj_add_uint(d,root,"status",200U)&&yyjson_mut_obj_add_val(d,root,"response",r)))&&
            yyjson_mut_obj_add_uint(d,r,"status_code",code)&&yyjson_mut_obj_add_val(d,r,"headers",h)&&
            project_headers(d,h,fields,count)&&yyjson_mut_obj_add_strn(d,r,"body_base64",(char*)base64,encoded)&&
            yyjson_mut_obj_add_strn(d,r,"url",url,url_len)&&yyjson_mut_obj_add_bool(d,r,"truncated",!empty&&body->truncated);
    }
    if(ok)*out=yyjson_mut_write(d,0,NULL);
done:
    free(base64);yyjson_mut_doc_free(d);return *out!=NULL||failed(e);
}

bool vr_egress_response_project(unsigned code,const char *url,size_t url_len,
    const vr_egress_response_field *fields,size_t count,unsigned hop,unsigned max_redirects,
    const vr_egress_response_body *body,char **out,vr_egress_fetch_error *e){
    return response_project(false,code,url,url_len,fields,count,hop,max_redirects,body,out,e);
}
bool vr_egress_response_http(unsigned code,const char *url,size_t url_len,
    const vr_egress_response_field *fields,size_t count,unsigned hop,unsigned max_redirects,
    const vr_egress_response_body *body,char **out,vr_egress_fetch_error *e){
    return response_project(true,code,url,url_len,fields,count,hop,max_redirects,body,out,e);
}
