#include "videoroll/bilibili_type.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define PARTITION_LIMIT (2U*1024U*1024U)
#define MODEL_LIMIT (128U*1024U)
#define OPTION_LIMIT 1000U
#define NAME_LIMIT 100U
#define DEPTH_LIMIT 12U
#define PATH_LIMIT ((DEPTH_LIMIT+1U)*(NAME_LIMIT*4U+1U))
#define PROMPT_LIMIT (OPTION_LIMIT*(PATH_LIMIT+32U)+9000U)

typedef struct {int64_t id;char *path;size_t length;} option;
struct vr_bili_type_context {
    option options[OPTION_LIMIT];
    size_t count;
    char *text;
    size_t text_length;
};

typedef struct {char *data;size_t size,capacity;} buffer;
static bool append(buffer *b,const char *p,size_t n,size_t limit,vr_error *e){
    if((n&&!p)||b->size>limit||n>limit-b->size){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"type recommendation text exceeds budget");return false;}
    size_t needed=b->size+n+1U;
    if(needed>b->capacity){
        size_t cap=b->capacity?b->capacity:512U;
        while(cap<needed){
            if(cap>(limit+1U)/2U){cap=limit+1U;break;}
            cap*=2U;
        }
        char *resized=realloc(b->data,cap);
        if(!resized){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");return false;}
        b->data=resized;b->capacity=cap;
    }
    if(n)memcpy(b->data+b->size,p,n);
    b->size+=n;b->data[b->size]=0;return true;
}
static bool text(buffer *b,const char *p,vr_error *e){return append(b,p,strlen(p),PROMPT_LIMIT,e);}
static bool integer(yyjson_val *v,int64_t *out,bool allow_string){
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX){*out=(int64_t)yyjson_get_uint(v);return true;}
    if(!allow_string||!yyjson_is_str(v))return false;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),at=0;
    if(!n)return false;
    if(s[0]=='+'||s[0]=='-')at=1U;
    if(at==n)return false;
    for(size_t i=at;i<n;i++)if(s[i]<'0'||s[i]>'9')return false;
    char *end=NULL;errno=0;intmax_t number=strtoimax(s,&end,10);
    if(errno||end!=s+n||number<INT64_MIN||number>INT64_MAX)return false;
    *out=(int64_t)number;return true;
}
static bool canonical(const char *raw,size_t n,size_t limit,yyjson_doc **out,vr_error *e){
    vr_json_document *parsed=NULL;char *canonical_json=NULL;size_t size=0;
    bool ok=vr_json_parse(raw,n,limit,&parsed,e)&&
            vr_json_write_canonical(parsed,limit,&canonical_json,&size,e)&&
            (*out=yyjson_read(canonical_json,size,0U))!=NULL;
    free(canonical_json);vr_json_document_free(parsed);return ok;
}
static bool trim(const char **s,size_t *n){
    size_t start,length;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&length))return false;
    *s+=start;*n=length;return true;
}
/* Prefix length in bytes, counting Unicode codepoints, not UTF-8 bytes. */
static size_t take_chars(const char *s,size_t n,size_t max,bool *truncated){
    int32_t i=0;size_t count=0;
    if(n>INT32_MAX){*truncated=true;return 0;}
    while(i<(int32_t)n&&count<max){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0){*truncated=true;return 0;}
        count++;
    }
    *truncated=(size_t)i<n;return (size_t)i;
}
static bool walk(vr_bili_type_context *ctx,yyjson_val *v,char path[PATH_LIMIT+1U],size_t length,
                 unsigned depth,vr_error *e){
    if(depth>DEPTH_LIMIT||ctx->count>=OPTION_LIMIT||!yyjson_is_obj(v))return true;
    yyjson_val *name_value=yyjson_obj_get(v,"name");
    const char *name=yyjson_get_str(name_value);
    size_t name_length=yyjson_get_len(name_value);
    if(!name){name="";name_length=0;}
    if(!trim(&name,&name_length))return false;
    size_t used=length;
    if(name_length){
        bool truncated=false;
        size_t bytes=take_chars(name,name_length,NAME_LIMIT,&truncated);
        if(used)path[used++]='/';
        if(bytes>PATH_LIMIT-used)return false;
        memcpy(path+used,name,bytes);used+=bytes;
    }
    path[used]=0;
    yyjson_val *children=yyjson_obj_get(v,"children");
    if(yyjson_is_arr(children)&&yyjson_arr_size(children)){
        size_t i,max;yyjson_val *child;
        yyjson_arr_foreach(children,i,max,child){
            if(!walk(ctx,child,path,used,depth+1U,e))return false;
            if(ctx->count>=OPTION_LIMIT)break;
        }
        return true;
    }
    int64_t id;
    if(!name_length||!integer(yyjson_obj_get(v,"id"),&id,true)||id<=0)return true;
    for(size_t i=0;i<ctx->count;i++)if(ctx->options[i].id==id)return true;
    char *copy=malloc(used+1U);
    if(!copy){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");return false;}
    memcpy(copy,path,used);copy[used]=0;
    ctx->options[ctx->count++]=(option){id,copy,used};
    return true;
}
void vr_bili_type_context_free(vr_bili_type_context *ctx){
    if(!ctx)return;
    for(size_t i=0;i<ctx->count;i++)free(ctx->options[i].path);
    free(ctx->text);free(ctx);
}
static bool selected_text(vr_bili_type_context *ctx,const char *summary,size_t sn,
                          const char *request,size_t rn,vr_error *e){
    /* The Rust SQL NULLIF(btrim(summary),'') supplies a nonempty summary or
     * NULL. Strip ASCII spaces at this stage, then trim Unicode after choice. */
    if(summary){
        while(sn&&summary[0]==' '){summary++;sn--;}
        while(sn&&summary[sn-1U]==' ')sn--;
    }
    const char *v=sn?summary:request;
    size_t n=sn?sn:rn;
    if(!v){v="";n=0;}
    if(!trim(&v,&n)||!n){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"missing text (and no task summary found)");return false;}
    bool truncated=false;
    size_t bytes=take_chars(v,n,2000U,&truncated);
    if(truncated)bytes=take_chars(v,n,1999U,&truncated);
    ctx->text_length=bytes+(truncated?3U:0U);
    ctx->text=malloc(ctx->text_length+1U);
    if(!ctx->text){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");return false;}
    memcpy(ctx->text,v,bytes);
    if(truncated)memcpy(ctx->text+bytes,"…",3U);
    ctx->text[ctx->text_length]=0;return true;
}
static bool body(vr_bili_type_context *ctx,const vr_bili_type_model *model,char **request,vr_error *e){
    static const char prefix[]="你是 B 站投稿分区（tid/typeid）助手。请根据输入文本，选择最合适的一个分区。\n要求：\n- 必须从提供的候选列表中选择，输出的 typeid 必须在候选列表里；\n- 只输出 JSON 对象，字段为：typeid（数字）与 reason（字符串，<=80字）。\n\n输入文本：\n";
    static const char choices[]="\n\n候选分区（每行：typeid<TAB>path）：\n";
    static const char suffix[]="\n\n输出 JSON：\n{ \"typeid\": 0, \"reason\": \"\" }";
    buffer prompt={0};
    yyjson_mut_doc *doc=NULL;bool ok=false;
    if(!text(&prompt,prefix,e)||!append(&prompt,ctx->text,ctx->text_length,PROMPT_LIMIT,e)||!text(&prompt,choices,e))goto done;
    for(size_t i=0;i<ctx->count;i++){
        char id[32];int n=snprintf(id,sizeof(id),"%" PRId64 "\t",ctx->options[i].id);
        if(n<0||(size_t)n>=sizeof(id)||(i&&!text(&prompt,"\n",e))||
           !append(&prompt,id,(size_t)n,PROMPT_LIMIT,e)||
           !append(&prompt,ctx->options[i].path,ctx->options[i].length,PROMPT_LIMIT,e))goto done;
    }
    if(!text(&prompt,suffix,e))goto done;
    doc=yyjson_mut_doc_new(NULL);
    if(!doc)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(doc),*format=yyjson_mut_obj(doc),
      *messages=yyjson_mut_arr(doc),*sys=yyjson_mut_obj(doc),*user=yyjson_mut_obj(doc);
    bool openai=!strcmp(model->api_type,"openai");
    bool reasoning=openai&&strcmp(model->reasoning_effort,"default")!=0;
    if(!root||!format||!messages||!sys||!user||
       !yyjson_mut_obj_add_str(doc,root,"model",model->model)||
       (!reasoning&&!yyjson_mut_obj_add_real(doc,root,"temperature",0.0))||
       !yyjson_mut_obj_add_str(doc,format,"type","json_object")||
       !yyjson_mut_obj_add_val(doc,root,"response_format",format)||
       !yyjson_mut_obj_add_str(doc,sys,"role","system")||
       !yyjson_mut_obj_add_str(doc,sys,"content","Return ONLY valid JSON (no markdown, no extra text).")||
       !yyjson_mut_obj_add_str(doc,user,"role","user")||
       !yyjson_mut_obj_add_val(doc,user,"content",yyjson_mut_strncpy(doc,prompt.data,prompt.size))||
       !yyjson_mut_arr_append(messages,sys)||!yyjson_mut_arr_append(messages,user)||
       !yyjson_mut_obj_add_val(doc,root,"messages",messages))goto done;
    if(model->has_output_limit&&!yyjson_mut_obj_add_uint(doc,root,reasoning?"max_completion_tokens":"max_tokens",
        model->output_limit>1024U?1024U:model->output_limit))goto done;
    if(openai&&model->fast_mode&&!yyjson_mut_obj_add_str(doc,root,"service_tier","priority"))goto done;
    if(reasoning&&!yyjson_mut_obj_add_str(doc,root,"reasoning_effort",model->reasoning_effort))goto done;
    yyjson_mut_doc_set_root(doc,root);*request=yyjson_mut_write(doc,0U,NULL);
    ok=*request!=NULL;
done:
    yyjson_mut_doc_free(doc);free(prompt.data);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");
    return ok;
}
bool vr_bili_type_prepare(const char *raw,size_t length,const char *summary,size_t sn,
                          const char *input,size_t in,const vr_bili_type_model *model,
                          vr_bili_type_context **context,char **request,vr_error *e){
    *context=NULL;*request=NULL;vr_error_clear(e);
    vr_bili_type_context *ctx=calloc(1U,sizeof(*ctx));
    yyjson_doc *doc=NULL;bool ok=false;
    if(!ctx){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");goto done;}
    if(!model||!model->model||!model->api_type||!model->reasoning_effort){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid model inputs");goto done;
    }
    if(!selected_text(ctx,summary,sn,input,in,e))goto done;
    if(!canonical(raw,length,PARTITION_LIMIT,&doc,e)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili metadata returned invalid JSON");goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(doc);int64_t code;
    if(!integer(yyjson_obj_get(root,"code"),&code,false)||code!=0){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili partition service returned an error");goto done;
    }
    yyjson_val *nodes=yyjson_obj_get(yyjson_obj_get(root,"data"),"typelist");
    if(yyjson_is_arr(nodes)){
        size_t i,max;yyjson_val *node;char path[PATH_LIMIT+1U]={0};
        yyjson_arr_foreach(nodes,i,max,node){
            if(!walk(ctx,node,path,0,0,e))goto done;
            if(ctx->count>=OPTION_LIMIT)break;
        }
    }
    if(!ctx->count){vr_error_set(e,VR_ERROR_UNAVAILABLE,"bilibili typelist is empty");goto done;}
    if(!body(ctx,model,request,e))goto done;
    *context=ctx;ctx=NULL;ok=true;
done:
    yyjson_doc_free(doc);vr_bili_type_context_free(ctx);return ok;
}
bool vr_bili_type_choose(const vr_bili_type_context *ctx,bool available,const char *content,size_t length,
                        char **response,vr_error *e){
    *response=NULL;vr_error_clear(e);
    yyjson_doc *doc=NULL;yyjson_mut_doc *out=NULL;bool ok=false;
    const option *chosen=NULL;const char *reason="AI type recommendation unavailable";size_t rn=strlen(reason);
    if(available){
        if(!canonical(content,length,MODEL_LIMIT,&doc,e)){
            reason="AI type recommendation invalid JSON";rn=strlen(reason);
        }else{
            int64_t id;yyjson_val *root=yyjson_doc_get_root(doc);
            if(integer(yyjson_obj_get(root,"typeid"),&id,true)&&id>0)
                for(size_t i=0;i<ctx->count;i++)if(ctx->options[i].id==id){chosen=&ctx->options[i];break;}
            if(chosen){
                yyjson_val *v=yyjson_obj_get(root,"reason");
                reason=yyjson_get_str(v);rn=yyjson_get_len(v);
                if(!reason){reason="";rn=0;}
                if(!trim(&reason,&rn))goto done;
            }else{reason="typeid not in candidate list";rn=strlen(reason);}
        }
    }
    out=yyjson_mut_doc_new(NULL);
    if(!out)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(out);
    if(!root||!yyjson_mut_obj_add_bool(out,root,"ok",chosen!=NULL)||
       !yyjson_mut_obj_add_val(out,root,"typeid",chosen?yyjson_mut_sint(out,chosen->id):yyjson_mut_null(out))||
       !yyjson_mut_obj_add_val(out,root,"path",chosen?yyjson_mut_strncpy(out,chosen->path,chosen->length):yyjson_mut_null(out))||
       !yyjson_mut_obj_add_val(out,root,"reason",yyjson_mut_strncpy(out,reason,rn))||
       !yyjson_mut_obj_add_val(out,root,"used_text",yyjson_mut_strncpy(out,ctx->text,ctx->text_length)))goto done;
    yyjson_mut_doc_set_root(out,root);*response=yyjson_mut_write(out,0U,NULL);ok=*response!=NULL;
done:
    yyjson_doc_free(doc);yyjson_mut_doc_free(out);
    if(ok)vr_error_clear(e);
    else if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"type recommendation allocation failed");
    return ok;
}
