#define _POSIX_C_SOURCE 200809L
#include "videoroll/whisper_snapshot_control.h"
#include "videoroll/subtitle_model_download_test.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <unicode/utf8.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#define URL_CAP 16384U
struct vr_whisper_snapshot_plan {vr_snapshot_request_result tuple;char *manifest,*embedding_root;bool embedding;};
static bool ordinary(unsigned char c){
    return(c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        c=='-'||c=='_'||c=='.'||c=='~';
}
static bool segment_safe(const char *s,size_t n){
    if(!s||!n||n>4096U||memchr(s,0,n)||memchr(s,'\\',n))return false;
    if((n==1U&&s[0]=='.')||(n==2U&&!memcmp(s,"..",2U)))return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0||cp<=31||(cp>=127&&cp<=159))return false;}
    return true;
}
typedef struct {char *s;size_t n;} url_buffer;
static bool append(url_buffer *b,const char *s,size_t n){
    if(n>=URL_CAP-b->n)return false;
    memcpy(b->s+b->n,s,n);b->n+=n;b->s[b->n]=0;return true;
}
static bool literal(url_buffer *b,const char *s){return append(b,s,strlen(s));}
/* WHATWG path_segments_mut pushes one segment, including slash within
 * revision as %2F, and percent itself as %25. Ordinary filename bytes,
 * UTF8, space and known segment-escaped bytes have unambiguous encoding.
 * Hold other reserved ASCII until exact URL crate differential. */
static bool segment(url_buffer *b,const char *s,size_t n,bool slash_inside){
    static const char hex[]="0123456789ABCDEF";
    if(!segment_safe(s,n))return false;
    for(size_t i=0;i<n;++i){
        unsigned char ch=(unsigned char)s[i];
        if(ordinary(ch)){if(!append(b,s+i,1U))return false;continue;}
        if(!(ch>=0x80U||ch==' '||ch=='%'||ch=='?'||ch=='#'||ch=='"'||
             ch=='<'||ch=='>'||ch=='{'||ch=='}'||ch==0x60U||(slash_inside&&ch=='/')))return false;
        const char escaped[3]={'%',hex[ch>>4U],hex[ch&15U]};
        if(!append(b,escaped,sizeof(escaped)))return false;
    }
    return true;
}
static bool path(url_buffer *b,const char *s,size_t n,size_t max_parts){
    if(!s||!n||n>4096U)return false;
    size_t start=0,count=0;
    for(size_t i=0;i<=n;++i){
        if(i<n&&s[i]!='/')continue;
        if(++count>max_parts||!segment_safe(s+start,i-start)||!literal(b,"/")||
           !segment(b,s+start,i-start,false))return false;
        start=i+1U;
    }
    return count>0;
}
static char *url(const vr_snapshot_request_result *t,const char *filename,size_t n){
    if(!t||!t->ready)return NULL;
    url_buffer b={.s=malloc(URL_CAP)};if(!b.s)return NULL;
    b.s[0]=0;
    bool manifest=filename==NULL;
    bool ok=literal(&b,manifest?"https://huggingface.co/api/models":"https://huggingface.co")&&
        path(&b,t->repo,strlen(t->repo),2U)&&literal(&b,manifest?"/revision/":"/resolve/")&&
        segment(&b,t->revision,strlen(t->revision),true);
    if(ok&&!manifest)ok=path(&b,filename,n,50U);
    if(!ok){free(b.s);return NULL;}return b.s;
}
static vr_snapshot_text span(yyjson_val *v){
    return yyjson_is_str(v)?(vr_snapshot_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_snapshot_text){0};
}
bool vr_whisper_snapshot_begin_typed(const char *body,size_t length,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,unsigned *status,char **detail,bool *plain){
    if(!out||*out||!status||!detail||*detail||!plain)return false;
    *status=501;*plain=false;
    bool preflight_plain=false,qualified=false;char *preflight=NULL;
    int rc=vr_subtitle_model_download_qualify(body,length,cancel,&preflight,&preflight_plain,&qualified);
    if(rc!=501||!qualified){*status=(unsigned)rc;*detail=preflight;*plain=preflight_plain;return false;}
    free(preflight);
    /* Pure typed extraction only: this separate draft target has no live
     * transport or file activation. Future caller must own raw/auth gate. */
    char *copy=calloc(1U,length+YYJSON_PADDING_SIZE);if(!copy){*status=500;return false;}
    memcpy(copy,body,length);yyjson_doc *d=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,NULL);
    bool ok=false;vr_whisper_snapshot_plan *p=NULL;
    if(!d)goto done;
    yyjson_val *root=yyjson_doc_get_root(d),*v[5]={0};
    static const char *const fields[]={"engine","model","name","revision","force"};
    for(size_t i=0;i<5U;++i)v[i]=yyjson_is_obj(root)?yyjson_obj_get(root,fields[i]):yyjson_arr_get(root,i);
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    vr_snapshot_request_input in={.typed=true,.gate={gate,gate?strlen(gate):0U},
        .engine=span(v[0]),.model=span(v[1]),.name=span(v[2]),.revision=span(v[3]),
        .force=yyjson_is_bool(v[4])&&yyjson_get_bool(v[4])};
    if(in.engine.data){
        size_t off=0,n=0;
        if(!vr_management_trim_unicode_space(in.engine.data,in.engine.len,&off,&n))goto done;
        /* Dedicated embedding wrapper/source plan belongs to B109. */
        if(n==9U&&!strncasecmp(in.engine.data+off,"embedding",9U))goto done;
    }
    vr_snapshot_request_result t=vr_snapshot_request_tuple(&in);
    if(!t.ready){*status=t.status?t.status:501U;goto done;}
    if(cancel&&atomic_load(cancel)){*status=503;goto done;}
    p=calloc(1,sizeof(*p));if(!p){*status=500;goto done;}
    p->tuple=t;p->manifest=url(&t,NULL,0);
    if(!p->manifest)goto done;
    *out=p;p=NULL;*status=0;ok=true;
done:vr_whisper_snapshot_free(p);yyjson_doc_free(d);
    vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);
    if(!ok&&!*detail)*detail=strdup("{\"detail\":\"Whisper snapshot control held\"}");
    return ok;
}
bool vr_whisper_snapshot_begin(const char *body,size_t length,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,unsigned *status,char **detail){
    bool plain=false;return vr_whisper_snapshot_begin_typed(body,length,cancel,out,status,detail,&plain);
}
#if !defined(VR_MODEL_DOMAIN_HF_ONLY) || VR_MODEL_DOMAIN_HF_ONLY != 1
static bool ordinary_root(const char *p){
    if(!p||p[0]!='/'||!p[1])return false;
    size_t len=strnlen(p,8193U);if(len>8192U||p[len-1U]=='/')return false;
    size_t at=1U;
    for(size_t i=1U;i<=len;++i){
        if(i<len&&p[i]!='/')continue;
        if(!segment_safe(p+at,i-at))return false;
        at=i+1U;
    }
    return true;
}
static bool embedding_error(vr_embedding_download_error *e,unsigned status,const char *detail){
    if(e){*e=(vr_embedding_download_error){.status=status};
        (void)snprintf(e->detail,sizeof(e->detail),"%s",detail);}
    return false;
}
bool vr_embedding_snapshot_prepare(const vr_embedding_download_request *req,
    const vr_embedding_download_config *cfg,const char *approved_root,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,vr_embedding_download_error *e){
    if(!out||*out)return embedding_error(e,500U,"internal server error");
    vr_snapshot_request_result tuple={0};char *selected=NULL;
    if(!vr_embedding_download_materialize_request(req,cfg,cancel,&tuple,&selected,e))return false;
    /* Do not turn legacy arbitrary path selection into write authority.
     * Hold alternate paths, even valid aliases, until operator root proof. */
    if(!ordinary_root(selected)||!ordinary_root(approved_root)||strcmp(selected,approved_root)){
        free(selected);return embedding_error(e,503U,"embedding download root outside qualified scope");
    }
    if(cancel&&atomic_load(cancel)){free(selected);return embedding_error(e,503U,"embedding download canceled");}
    vr_whisper_snapshot_plan *p=calloc(1,sizeof(*p));
    if(!p){free(selected);return embedding_error(e,500U,"internal server error");}
    p->tuple=tuple;p->embedding=true;p->embedding_root=selected;
    p->manifest=url(&tuple,NULL,0);
    if(!p->manifest){vr_whisper_snapshot_free(p);return embedding_error(e,503U,"embedding model URL outside qualified scope");}
    *out=p;if(e)*e=(vr_embedding_download_error){0};return true;
}
#else
/* Exclude unrelated embedding settings/materialization from the private
 * Whisper archive. No effect or success is fabricated for that API. */
bool vr_embedding_snapshot_prepare(const vr_embedding_download_request *req,
    const vr_embedding_download_config *cfg,const char *approved_root,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,vr_embedding_download_error *e){
    (void)req;(void)cfg;(void)approved_root;(void)cancel;(void)out;
    if(e){*e=(vr_embedding_download_error){.status=503U};
        (void)snprintf(e->detail,sizeof(e->detail),"embedding outside private Whisper scope");}
    return false;
}
#endif
bool vr_snapshot_plan_is_embedding(const vr_whisper_snapshot_plan *p){return p&&p->embedding;}
const char *vr_snapshot_plan_embedding_root(const vr_whisper_snapshot_plan *p){return p?p->embedding_root:NULL;}
const vr_snapshot_request_result *vr_whisper_snapshot_tuple(const vr_whisper_snapshot_plan *p){return p?&p->tuple:NULL;}
const char *vr_whisper_snapshot_manifest_url(const vr_whisper_snapshot_plan *p){return p?p->manifest:NULL;}
bool vr_whisper_snapshot_blob_url(const vr_whisper_snapshot_plan *p,const char *name,size_t n,char **out){
    if(!out)return false;
    *out=NULL;if(!p||!name||!n)return false;
    *out=url(&p->tuple,name,n);return *out!=NULL;
}
void vr_whisper_snapshot_free(vr_whisper_snapshot_plan *p){if(p){free(p->manifest);free(p->embedding_root);free(p);}}
