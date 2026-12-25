#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_asr_execution.h"
#include "videoroll/subtitle_asr_success.h"
#include "videoroll/subtitle_diagnostic_transport.h"
#include "videoroll/asr_diagnostic_media.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#if defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include <curl/curl.h>
#include <openssl/evp.h>
#include <math.h>
#define FORM_MAX (256U*1024U)
typedef struct {char *data;size_t n;} wire;
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static uint64_t elapsed(int64_t start){int64_t now=now_ms();return now>=start?(uint64_t)(now-start):0U;}
static yyjson_val *field(yyjson_val *root,const char *name){
    yyjson_val *k,*v,*last=NULL;size_t i,n,m=strlen(name);
    if(yyjson_is_obj(root))yyjson_obj_foreach(root,i,n,k,v)
        if(yyjson_get_len(k)==m&&!memcmp(yyjson_get_str(k),name,m))last=v;
    return last;
}
static char *text(yyjson_val *root,const char *name,const char *fallback){
    yyjson_val *v=field(root,name);const char *s=yyjson_get_str(v);size_t n=s?yyjson_get_len(v):strlen(fallback),at=0,len=0;
    if(!s)s=fallback;
    if(memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&at,&len))return NULL;
    return strndup(s+at,len);
}
static int failure(vr_asr_test_kind kind,const char *message,int64_t started,char **out){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    bool ok=o&&yyjson_mut_obj_add_bool(d,o,"ok",false)&&yyjson_mut_obj_add_null(d,o,"status_code")&&
        yyjson_mut_obj_add_uint(d,o,"elapsed_ms",elapsed(started))&&yyjson_mut_obj_add_strcpy(d,o,"text","")&&
        yyjson_mut_obj_add_uint(d,o,"segments",0)&&yyjson_mut_obj_add_strcpy(d,o,"error",message);
    if(ok&&kind==VR_ASR_TEST_EXTERNAL)ok=yyjson_mut_obj_add_real(d,o,"longest_segment_seconds",0.)&&
        yyjson_mut_obj_add_uint(d,o,"longest_segment_chars",0);
    if(ok)yyjson_mut_doc_set_root(d,o);
    *out=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);return *out?200:500;
}
static bool copy_secret(char **key,size_t *key_n,const char *s,size_t n){
    char *p=malloc(n+1U);if(!p)return false;
    memcpy(p,s,n);p[n]=0;*key=p;*key_n=n;return true;
}
static bool key_load(yyjson_val *input,yyjson_val *stored,const char *section,const char *env_key,
    char **key,size_t *key_n,bool *provided,vr_error *e){
    *key=NULL;*key_n=0;*provided=false;
    char *req=text(input,"api_key","");if(!req)return false;
    size_t n=strlen(req);
    if(n){*key=req;*key_n=n;*provided=true;return true;}
    free(req);
    yyjson_val *v=field(field(stored,section),"api_key_enc");
    const char *encoded=yyjson_get_str(v);
    if(!vr_secret_compat_decode(encoded?encoded:"",encoded?yyjson_get_len(v):0U,key,key_n,e))return false;
    if(*key_n>16384U||(*key&&(memchr(*key,'\r',*key_n)||memchr(*key,'\n',*key_n)))){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored translation token");return false;
    }
    if(!*key&&env_key&&*env_key&&!copy_secret(key,key_n,env_key,strlen(env_key)))return false;
    return true;
}
/* Match ordinary original URL path shaping, conservatively hold query/
 * fragment, alternate control/Unicode/authority semantics, and plaintext
 * destinations. B92 transport independently checks all-address public TLS. */
static char *audio_url(const char *base,bool *held){
    *held=false;CURLU *u=curl_url();
    char *scheme=NULL,*host=NULL,*path=NULL,*url=NULL,*out=NULL;
    if(!u||!base||strlen(base)>2048U)goto done;
    for(const unsigned char *p=(const unsigned char *)base;*p;++p)
        if(*p<=0x20U||*p>=0x7fU||*p=='\\'){*held=true;goto done;}
    if(strchr(base,'?')||strchr(base,'#')){*held=true;goto done;}
    const char *authority=strstr(base,"://");
    if(!authority)goto done;
    authority+=3;
    if(memchr(authority,'%',strcspn(authority,"/"))){*held=true;goto done;}
    if(curl_url_set(u,CURLUPART_URL,base,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK||!*host)goto done;
    if(strcmp(scheme,"http")&&strcmp(scheme,"https"))goto done;
    if(strcmp(scheme,"https")){*held=true;goto done;}
    if(curl_url_get(u,CURLUPART_PATH,&path,0)!=CURLUE_OK)goto done;
    size_t n=strlen(path);while(n&&path[n-1]=='/')--n;
    static const char suffix[]="/audio/transcriptions",chat[]="/chat/completions";
    if(n<sizeof(suffix)-1U||memcmp(path+n-(sizeof(suffix)-1U),suffix,sizeof(suffix)-1U)){
        if(n>=sizeof(chat)-1U&&!memcmp(path+n-(sizeof(chat)-1U),chat,sizeof(chat)-1U))n-=sizeof(chat)-1U;
        char adjusted[2080];if(n+sizeof(suffix)+3U>sizeof(adjusted))goto done;
        memcpy(adjusted,path,n);
        if(n<3U||memcmp(path+n-3U,"/v1",3U)){memcpy(adjusted+n,"/v1",3U);n+=3U;}
        memcpy(adjusted+n,suffix,sizeof(suffix));
        if(curl_url_set(u,CURLUPART_PATH,adjusted,0)!=CURLUE_OK)goto done;
    }
    if(curl_url_get(u,CURLUPART_URL,&url,CURLU_NO_DEFAULT_PORT)==CURLUE_OK)out=strdup(url);
done:curl_free(scheme);curl_free(host);curl_free(path);curl_free(url);if(u)curl_url_cleanup(u);return out;
}
static bool clean_cf_path(const char *account,const char *model){
    if(!*account||strncmp(model,"@cf/",4U)||!model[4])return false;
    for(const char *p=model;*p;){
        size_t n=strcspn(p,"/");
        if(!n||(n==1U&&p[0]=='.')||(n==2U&&!memcmp(p,"..",2U)))return false;
        p+=n;if(*p=='/'){++p;if(!*p)return false;}
    }
    return true;
}
static char *cf_url(const char *account,const char *model){
    if(!clean_cf_path(account,model))return NULL;
    size_t cap=strlen(account)+strlen(model)+80U;
    char *out=malloc(cap);if(!out)return NULL;
    (void)snprintf(out,cap,"https://api.cloudflare.com/client/v4/accounts/%s/ai/run/%s",account,model);
    return out;
}
static bool append(wire *w,const void *data,size_t n){
    if(w->n>FORM_MAX||n>FORM_MAX-w->n)return false;
    memcpy(w->data+w->n,data,n);w->n+=n;return true;
}
static bool add(wire *w,const char *s){return append(w,s,strlen(s));}
static bool boundary_present(const void *data,size_t n){
    static const char marker[]=VR_ASR_WIRE_BOUNDARY;
    const unsigned char *p=data;size_t m=sizeof(marker)-1U;
    if(n<m)return false;
    for(size_t i=0;i<=n-m;++i)if(!memcmp(p+i,marker,m))return true;
    return false;
}
static bool part_text(wire *w,const char *name,const char *value){
    return !boundary_present(value,strlen(value))&&add(w,"--" VR_ASR_WIRE_BOUNDARY "\r\nContent-Disposition: form-data; name=\"")&&
        add(w,name)&&add(w,"\"\r\n\r\n")&&add(w,value)&&add(w,"\r\n");
}
static char *option(yyjson_val *input,yyjson_val *settings,const char *request,const char *stored,const char *fallback){
    yyjson_val *v=field(input,request);
    if(!v||yyjson_is_null(v))v=field(settings,stored);
    if(yyjson_is_bool(v))return strdup(yyjson_get_bool(v)?"true":"false");
    if(yyjson_is_num(v)){
        if(!isfinite(yyjson_get_num(v)))return NULL;
        return yyjson_val_write(v,0,NULL);
    }
    if(yyjson_is_str(v)){
        const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
        return memchr(s,0,n)?NULL:strndup(s,n);
    }
    return strdup(fallback);
}
static bool multipart_body(yyjson_val *input,yyjson_val *settings,const char *model,
    const uint8_t *audio,size_t n,bool flac,bool external,bool minimal,wire *w){
    memset(w,0,sizeof(*w));w->data=malloc(FORM_MAX);if(!w->data)return false;
    if(!audio||!n||boundary_present(audio,n)||
       !part_text(w,"model",model)||!part_text(w,"response_format","verbose_json")||
       (!minimal&&!part_text(w,"temperature","0")))goto bad;
    if(!add(w,"--" VR_ASR_WIRE_BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"")||
       !add(w,flac?"asr-test-part-1.flac":"asr-test.wav")||
       !add(w,"\"\r\nContent-Type: ")||!add(w,flac?"audio/flac":"audio/wav")||
       !add(w,"\r\n\r\n")||!append(w,audio,n)||!add(w,"\r\n"))goto bad;
    if(external&&!minimal){
        static const struct {const char *field,*request,*stored,*fallback;} options[]={
            {"batch_size","batch_size","external_whisper_batch_size","1"},
            {"vad_filter","vad_enabled","external_whisper_vad_enabled","true"},
            {"vad_threshold","vad_threshold","external_whisper_vad_threshold","0.5"},
            {"min_silence_duration_ms","min_silence_ms","external_whisper_min_silence_ms","2000"},
            {"speech_pad_ms","speech_pad_ms","external_whisper_speech_pad_ms","400"},
            {"condition_on_previous_text","condition_on_previous_text","external_whisper_condition_on_previous_text","true"}
        };
        if(!part_text(w,"beam_size","5"))goto bad;
        for(size_t i=0;i<sizeof(options)/sizeof(*options);++i){
            char *v=option(input,settings,options[i].request,options[i].stored,options[i].fallback);
            bool ok=v&&part_text(w,options[i].field,v);free(v);if(!ok)goto bad;
            if(i==0U&&!part_text(w,"word_timestamps","true"))goto bad;
        }
        if(!part_text(w,"no_speech_threshold","0.6")||!part_text(w,"log_prob_threshold","-1.0")||
           !part_text(w,"compression_ratio_threshold","2.4"))goto bad;
    }
    if(!add(w,"--" VR_ASR_WIRE_BOUNDARY "--\r\n"))goto bad;
    return true;
bad:vr_crypto_clear(w->data,FORM_MAX);free(w->data);memset(w,0,sizeof(*w));return false;
}
static bool cloudflare_body(const uint8_t wav[VR_ASR_WAV_BYTES],wire *w){
    memset(w,0,sizeof(*w));size_t cap=4U*((VR_ASR_WAV_BYTES+2U)/3U)+1U;
    unsigned char *b64=malloc(cap);if(!b64)return false;
    int encoded=EVP_EncodeBlock(b64,wav,(int)VR_ASR_WAV_BYTES);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    bool ok=encoded>=0&&(size_t)encoded==cap-1U&&o&&
        yyjson_mut_obj_add_val(d,o,"audio",yyjson_mut_strncpy(d,(const char *)b64,(size_t)encoded))&&
        yyjson_mut_obj_add_strcpy(d,o,"task","transcribe");
    if(ok){yyjson_mut_doc_set_root(d,o);w->data=yyjson_mut_write(d,0,&w->n);}
    yyjson_mut_doc_free(d);free(b64);return w->data!=NULL;
}
static void wire_clear(wire *w){if(w->data){vr_crypto_clear(w->data,w->n);free(w->data);}memset(w,0,sizeof(*w));}
static int result(vr_asr_test_kind kind,const vr_subtitle_diagnostic_result *r,int64_t start,char **response){
    char msg[256];bool cf=kind==VR_ASR_TEST_CLOUDFLARE;
    if(r->model.outcome==VR_MODEL_HTTP_ERROR){
        if(cf)(void)snprintf(msg,sizeof(msg),"stage is not available: Cloudflare Workers AI request failed (status=%ld)",r->model.status);
        else (void)snprintf(msg,sizeof(msg),"stage is not available: Whisper API failed (status=%ld): %s",r->model.status,
            r->raw_complete&&!r->raw_length?"":"[provider error body withheld]");
        return failure(kind,msg,start,response);
    }
    if(r->model.outcome==VR_MODEL_TRANSPORT_ERROR||r->model.outcome==VR_MODEL_READ_ERROR)
        return failure(kind,"upstream error: ASR transport failed",start,response);
    if(r->model.outcome!=VR_MODEL_SUCCESS||!r->raw_complete||!r->raw)return 501;
    /* Use raw-number JSON for syntax only. Exact numeric/lexical success
     * qualification is kept by existing ASR success parser. */
    yyjson_doc *d=yyjson_read(r->raw,r->raw_length,YYJSON_READ_NUMBER_AS_RAW);
    if(!d)return failure(kind,cf?"invalid input: Cloudflare Workers AI returned invalid JSON":
        "invalid input: Whisper API returned invalid JSON",start,response);
    yyjson_val *root=yyjson_doc_get_root(d);int rc=501;
    if(cf){
        yyjson_val *success=field(root,"success");
        if(yyjson_is_bool(success)&&!yyjson_get_bool(success)){
            yyjson_val *errors=field(root,"errors");
            rc=failure(kind,(!errors||yyjson_is_null(errors))?
                "invalid input: Cloudflare Workers AI request failed: null":
                "invalid input: Cloudflare Workers AI request failed: [provider errors withheld]",start,response);
            goto done;
        }
    }else if(!yyjson_is_obj(root)){
        rc=failure(kind,"invalid input: Whisper API response must be an object",start,response);goto done;
    }
    rc=vr_subtitle_asr_success(kind,r->raw,r->raw_length,elapsed(start),response);
done:yyjson_doc_free(d);return rc;
}
#endif

int vr_subtitle_asr_execute_snapshot(vr_asr_test_kind kind,const char *body,size_t length,
    yyjson_val *stored,yyjson_val *projected,const char *env_key,const char *test_base,
    const atomic_bool *cancel,char **response,bool *plain){
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
#if !defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)kind;(void)body;(void)length;(void)stored;(void)projected;(void)env_key;(void)test_base;(void)cancel;
    *response=strdup("{\"detail\":\"ASR test provider execution is not qualified\"}");return *response?501:500;
#else
    bool qualified=false;
    int rc=vr_subtitle_asr_test_qualify(kind,body,length,cancel,response,plain,&qualified);
    if(rc!=501||!qualified)return rc;
    free(*response);*response=NULL;
    int64_t started=now_ms();if(started<0)return 500;
    char *copy=calloc(1U,length+YYJSON_PADDING_SIZE),*model=NULL,*url=NULL,*provided_url=NULL,*key=NULL;
    size_t key_n=0;bool provided=false,held=false;uint8_t *flac=NULL;size_t flac_n=0;
    yyjson_doc *doc=NULL;wire payload={0};vr_subtitle_diagnostic_result receipt={0};vr_error error={0};
    uint8_t wav[VR_ASR_WAV_BYTES];rc=501;
    if(!copy||!active(cancel))goto done;
    memcpy(copy,body,length);doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU,NULL,NULL);if(!doc)goto done;
    yyjson_val *input=yyjson_doc_get_root(doc);bool external=kind==VR_ASR_TEST_EXTERNAL,cf=kind==VR_ASR_TEST_CLOUDFLARE;
    if(external){
        provided_url=text(input,"base_url","");if(!provided_url)goto done;
        url=audio_url(provided_url,&held);
        if(!url){if(!held)rc=failure(kind,"invalid input: ASR API URL invalid",started,response);goto done;}
    }
    const char *section=external?"external_whisper":cf?"cloudflare_workers_ai":"groq_whisper";
    if(!key_load(input,stored,section,env_key,&key,&key_n,&provided,&error)){
        if(error.code==VR_ERROR_INVALID_ARGUMENT)rc=failure(kind,"invalid input: invalid stored translation token",started,response);
        goto done;
    }
    model=text(input,"model",external?"whisper-1":cf?"":"whisper-large-v3-turbo");
    if(!model)goto done;
    if(external&&key_n&&!provided){
        /* A stored/env key is bound to the configured original endpoint,
         * not an arbitrary caller URL. Hold if the view is unqualified. */
        yyjson_val *configured_value=field(projected,"external_whisper_base_url");
        const char *configured=yyjson_get_str(configured_value);
        if(configured&&strlen(configured)!=yyjson_get_len(configured_value))goto done;
        bool hold_config=false;char *cfg=configured?audio_url(configured,&hold_config):NULL;
        bool same=cfg&&!strcmp(cfg,url);free(cfg);if(!same)goto done;
    }
    if(!external&&!key_n){
        rc=failure(kind,cf?"invalid input: Cloudflare Workers AI API key is not set":
            "invalid input: Groq Whisper API key is not set",started,response);goto done;
    }
    if(!external&&test_base)goto done; /* no test override through public egress */
    if(cf){
        char *account=text(input,"account_id","");if(!account)goto done;
        url=cf_url(account,model);free(account);if(!url)goto done;
    }else if(!external){url=audio_url("https://api.groq.com/openai/v1",&held);if(!url)goto done;}
    if(!active(cancel)||!vr_asr_silence_wav(wav))goto done;
    if(cf){if(!cloudflare_body(wav,&payload))goto done;}
    else if(external){if(!multipart_body(input,projected,model,wav,sizeof(wav),false,true,false,&payload))goto done;}
    else {
        if(!vr_asr_silence_flac(cancel,&flac,&flac_n)){
            if(active(cancel))rc=failure(kind,"stage is not available: Groq test FLAC conversion failed",started,response);
            goto done;
        }
        if(!multipart_body(input,projected,model,flac,flac_n,true,false,false,&payload))goto done;
    }
    if(!vr_subtitle_diagnostic_asr_post(url,key,key_n,payload.data,payload.n,!cf,cancel,&receipt,&error))goto done;
    if(external&&receipt.model.outcome==VR_MODEL_HTTP_ERROR&&
       (receipt.model.status==400||receipt.model.status==422)){
        /* Rust retries only this initial external response with minimal
         * form and fresh identical WAV; no temperature or extras. */
        vr_subtitle_diagnostic_result_clear(&receipt);wire_clear(&payload);
        if(!active(cancel)||!multipart_body(input,projected,model,wav,sizeof(wav),false,true,true,&payload)||
           !vr_subtitle_diagnostic_asr_post(url,key,key_n,payload.data,payload.n,true,cancel,&receipt,&error))goto done;
    }
    if(!active(cancel))goto done;
    rc=result(kind,&receipt,started,response);
done:
    vr_subtitle_diagnostic_result_clear(&receipt);wire_clear(&payload);free(flac);
    free(model);free(url);free(provided_url);vr_secret_compat_free(key,key_n);
    yyjson_doc_free(doc);if(copy){vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);}
    if(!active(cancel)){free(*response);*response=NULL;rc=503;}
    if(!*response){*response=strdup(rc==503?"{\"detail\":\"ASR test interrupted or held\"}":
        rc==500?"{\"detail\":\"internal server error\"}":"{\"detail\":\"ASR test provider execution is not qualified\"}");
        if(!*response)rc=500;}
    return rc;
#endif
}
