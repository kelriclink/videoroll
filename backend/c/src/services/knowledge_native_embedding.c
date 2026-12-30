#include "videoroll/knowledge_native_embedding.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <yyjson.h>

#define RESPONSE_LIMIT (5U*1024U*1024U)
typedef struct {
    char *body;
    size_t used;
    bool (*guard)(void *,vr_error *);
    void *context;
    vr_error *error;
} transfer;

static size_t receive(char *data,size_t size,size_t count,void *context){
    transfer *t=context;
    if(size && count>(RESPONSE_LIMIT-t->used)/size)return 0;
    memcpy(t->body+t->used,data,size*count);
    t->used+=size*count;
    return size*count;
}
static int progress(void *context,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;
    transfer *t=context;
    return !t->guard(t->context,t->error);
}
static bool endpoint(CURLU *url,const char *raw){
    char *scheme=NULL,*host=NULL,*path=NULL;
    bool ok=false;
    if(!raw||!*raw||strlen(raw)>4096||curl_url_set(url,CURLUPART_URL,raw,CURLU_DISALLOW_USER)||
       curl_url_get(url,CURLUPART_SCHEME,&scheme,0)||curl_url_get(url,CURLUPART_HOST,&host,0)||
       curl_url_get(url,CURLUPART_PATH,&path,0))goto done;
    if(strcmp(scheme,"https") && (strcmp(scheme,"http") ||
        (strcmp(host,"localhost") && strcmp(host,"127.0.0.1") && strcmp(host,"[::1]"))))goto done;
    size_t n=strlen(path);
    if(n<11||strcmp(path+n-11,"/embeddings")){
        while(n&&path[n-1]=='/')--n;
        char full[4110];
        if(n>4096)goto done;
        memcpy(full,path,n);memcpy(full+n,"/embeddings",12);
        if(curl_url_set(url,CURLUPART_PATH,full,0))goto done;
    }
    ok=true;
done:
    curl_free(scheme);curl_free(host);curl_free(path);return ok;
}

bool vr_knowledge_native_embedding(const char *sample,float *values,vr_rag_rank_query *request,
    bool (*guard)(void *,vr_error *),void *context,vr_error *error){
    const char *model=getenv("VIDEOROLL_V2_EMBEDDING_MODEL"),*key=getenv("VIDEOROLL_V2_EMBEDDING_KEY");
    if(!model||!*model||strlen(model)>VR_RAG_RANK_MAX_MODEL_BYTES||
       (key&&(strlen(key)>8192||strpbrk(key,"\r\n"))))return false;
    CURLU *url=curl_url();
    CURL *easy=curl_easy_init();
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    yyjson_doc *reply=NULL;
    struct curl_slist *headers=curl_slist_append(NULL,"Content-Type: application/json");
    char *body=NULL;
    transfer t={.guard=guard,.context=context,.error=error};
    bool ok=false;
    if(!url||!easy||!headers||!obj||!endpoint(url,getenv("VIDEOROLL_V2_EMBEDDING_ENDPOINT"))||
       !yyjson_mut_obj_add_str(doc,obj,"input",sample)||!yyjson_mut_obj_add_str(doc,obj,"model",model)||
       !yyjson_mut_obj_add_str(doc,obj,"encoding_format","float"))goto done;
    yyjson_mut_doc_set_root(doc,obj);
    body=yyjson_mut_write(doc,0,NULL);
    if(!body||!(t.body=malloc(RESPONSE_LIMIT)))goto done;
    if(key&&*key){
        char auth[8230];
        snprintf(auth,sizeof(auth),"Authorization: Bearer %s",key);
        struct curl_slist *next=curl_slist_append(headers,auth);
        if(!next)goto done;
        headers=next;
    }
#define SET(k,v) do{if(curl_easy_setopt(easy,CURLOPT_##k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLU,url);SET(PROXY,"");SET(FOLLOWLOCATION,0L);SET(NOSIGNAL,1L);SET(TIMEOUT,90L);
    SET(HTTPHEADER,headers);SET(POSTFIELDS,body);SET(WRITEFUNCTION,receive);SET(WRITEDATA,&t);
    SET(XFERINFOFUNCTION,progress);SET(XFERINFODATA,&t);SET(NOPROGRESS,0L);
#undef SET
    long status=0;
    if(curl_easy_perform(easy)!=CURLE_OK||curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&status)||
       status<200||status>=300){
        if(status>=400)vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG embedding HTTP %ld",status);
        goto done;
    }
    reply=yyjson_read(t.body,t.used,0);
    yyjson_val *v=yyjson_ptr_get(yyjson_doc_get_root(reply),"/data/0/embedding"),*item;
    size_t i,n;
    if(!yyjson_is_arr(v)||yyjson_arr_size(v)>VR_RAG_RANK_MAX_DIMENSIONS)goto done;
    yyjson_arr_foreach(v,i,n,item){
        if(!yyjson_is_num(item))goto done;
        values[i]=(float)yyjson_get_num(item);
    }
    vr_rag_rank_query candidate=*request;
    candidate.has_vector=true;candidate.vector=values;candidate.count=yyjson_arr_size(v);
    candidate.model=(vr_rag_rank_model){model,strlen(model)};
    vr_rag_rank_result validation;
    if(vr_rag_synthetic_rank(&candidate,NULL,0,&validation)!=VR_RAG_RANK_OK)goto done;
    *request=candidate;ok=true;
done:
    curl_easy_cleanup(easy);curl_url_cleanup(url);curl_slist_free_all(headers);
    free(body);free(t.body);yyjson_mut_doc_free(doc);yyjson_doc_free(reply);return ok;
}
