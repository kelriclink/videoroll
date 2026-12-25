#include "videoroll/subtitle_model_upload_draft.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define ZIP_WIRE_MAX (UINT64_C(20)*1024U*1024U*1024U)
#define ZIP_OUTPUT_MAX (UINT64_C(40)*1024U*1024U*1024U)
#define ZIP_MEMBER_MAX 100000U
#define CHUNK_MAX (256U*1024U)
#define FIELD_MAX 4096U
#define RECEIPT_PATH_MAX 4096U

/* No private registered operator authority exists; normal and manually
 * macro-enabled public calls fail before typed inputs or actual FS. */
static bool upload_authority(void){return false;}
typedef vr_upload_op_result zip_step;
#define ZIP_STEP_OK VR_UPLOAD_OP_OK
#define ZIP_STEP_EXISTS VR_UPLOAD_OP_EXISTS
#define ZIP_STEP_INVALID VR_UPLOAD_OP_INVALID
#define ZIP_STEP_LIMIT VR_UPLOAD_OP_LIMIT
#define ZIP_STEP_CANCELLED VR_UPLOAD_OP_CANCELLED
#define ZIP_STEP_IO VR_UPLOAD_OP_IO
#define ZIP_STEP_HELD VR_UPLOAD_OP_HELD
#define ZIP_STEP_COMMIT_UNKNOWN VR_UPLOAD_OP_UNCERTAIN
typedef vr_upload_operator_receipt zip_receipt;
struct vr_model_upload_draft {
    vr_model_upload_operator *reservation;
    const atomic_bool *cancel;uint64_t received;char name[65];
    bool retained;
};
static bool canceled(const atomic_bool *c){return c&&atomic_load(c);}
static bool ascii_alnum(unsigned char c){
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
}
static bool rust_white(UChar32 c){
    return(c>=9&&c<=13)||c==0x20||c==0x85||c==0xa0||c==0x1680||
      (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool utf8(vr_model_upload_text t){
    if(!t.data||t.length>FIELD_MAX||memchr(t.data,0,t.length))return false;
    for(int32_t i=0;i<(int32_t)t.length;){
        UChar32 c;U8_NEXT((const uint8_t *)t.data,i,(int32_t)t.length,c);if(c<0)return false;
    }
    return true;
}
static bool name(vr_model_upload_text t,char out[65]){
    if(!utf8(t))return false;
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t i=l;UChar32 c;U8_NEXT((const uint8_t *)t.data,i,r,c);if(!rust_white(c))break;l=i;}
    while(r>l){int32_t i=r;UChar32 c;U8_PREV((const uint8_t *)t.data,l,i,c);if(!rust_white(c))break;r=i;}
    size_t n=(size_t)(r-l);if(!n||n>64U||!ascii_alnum((unsigned char)t.data[l]))return false;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)t.data[l+(int32_t)i];if(!ascii_alnum(c)&&c!='.'&&c!='_'&&c!='-')return false;}
    memcpy(out,t.data+l,n);out[n]=0;return true;
}
static bool field_file(vr_model_upload_text t){return utf8(t)&&t.length==4U&&!memcmp(t.data,"file",4U);}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool zip_name(vr_model_upload_text t){
    if(!utf8(t)||t.length<4U)return false;
    const unsigned char *f=(const unsigned char *)t.data+t.length-4U;
    return f[0]=='.'&&lower(f[1])=='z'&&lower(f[2])=='i'&&lower(f[3])=='p';
}
static unsigned int status(zip_step step,const char **detail){
    switch(step){
    case ZIP_STEP_OK:*detail=NULL;return 100U;
    case ZIP_STEP_EXISTS:*detail="invalid input: model already exists; delete it first";return 400U;
    case ZIP_STEP_INVALID:*detail="invalid input: invalid ZIP archive or member";return 400U;
    case ZIP_STEP_LIMIT:*detail="zip exceeds qualified limits";return 413U;
    case ZIP_STEP_CANCELLED:*detail="model upload canceled";return 503U;
    case ZIP_STEP_HELD:case ZIP_STEP_COMMIT_UNKNOWN:*detail="model upload ownership or commit not qualified";return 501U;
    default:*detail="internal server error";return 500U;
    }
}
static bool dispose(vr_model_upload_draft **ticket,bool retain){
    if(!ticket||!*ticket)return true;
    vr_model_upload_draft *t=*ticket;
    if(retain||t->retained||!vr_upload_operator_dispose(&t->reservation)){
        t->retained=true;t->cancel=NULL;vr_upload_operator_retain(t->reservation);return false;
    }
    *ticket=NULL;free(t);return true;
}
bool vr_model_upload_draft_retained(const vr_model_upload_draft *ticket){return ticket&&ticket->retained;}
void vr_model_upload_draft_retain_uncertain(vr_model_upload_draft *t){
    if(t){t->retained=true;t->cancel=NULL;vr_upload_operator_retain(t->reservation);}
}
void vr_model_upload_draft_abort(vr_model_upload_draft **ticket){(void)dispose(ticket,false);}

unsigned int vr_model_upload_draft_begin(const vr_model_upload_admission *a,
    const atomic_bool *cancel,vr_model_upload_draft **ticket,const char **detail){
    (void)a;(void)cancel;
    if(!ticket||!detail)return 500U;
    if(*ticket){*detail="model upload ticket already exists";return 409U;}
    *detail="C model upload is not enabled";return 501U;
}
unsigned int vr_model_upload_draft_begin_qualified(const vr_model_upload_admission *a,
    const vr_upload_operator_input *operator,int64_t deadline,const atomic_bool *cancel,
    vr_model_upload_draft **ticket,const char **detail){
    if(!ticket||!detail)return 500U;
    if(*ticket){*detail="model upload ticket already exists";return 409U;}
    *detail="C model upload is not enabled";
    if(!upload_authority())return 501U;
    if(!a||!a->authenticated){*detail="Unauthorized";return 401U;}
    if(!a->canonical_raw_route){*detail="Not Found";return 404U;}
    /* The original extractors precede the first handler statement. A
     * future qualified parser must carry actual typed Query and Multipart
     * admission (including duplicate name, media type, boundary framing). */
    if(!a->query_extracted){*detail="Failed to deserialize query string";return 400U;}
    if(!a->multipart_extracted){*detail="Invalid multipart request";return 400U;}
    char qualified[65];if(!name(a->name,qualified)){*detail="invalid input: invalid model name";return 400U;}
    if(!a->writes_enabled){*detail="conflict: V1 model upload disabled";return 409U;}
    if(!a->first_field_present){*detail="invalid input: model upload file is required";return 400U;}
    if(!field_file(a->field)){*detail="invalid input: multipart field must be file";return 400U;}
    if(!zip_name(a->filename)){*detail="invalid input: only .zip is supported";return 400U;}
    if(canceled(cancel))return status(ZIP_STEP_CANCELLED,detail);
    vr_model_upload_draft *t=calloc(1,sizeof(*t));if(!t)return status(ZIP_STEP_IO,detail);
    t->cancel=cancel;memcpy(t->name,qualified,strlen(qualified)+1U);
    zip_step step=vr_upload_operator_reserve(operator,t->name,deadline,cancel,&t->reservation);
    *ticket=t;
    if(step!=ZIP_STEP_OK||!t->reservation){
        if(step==ZIP_STEP_OK)step=ZIP_STEP_COMMIT_UNKNOWN;
        if(!dispose(ticket,step==ZIP_STEP_COMMIT_UNKNOWN))step=ZIP_STEP_COMMIT_UNKNOWN;
        return status(step,detail);
    }
    if(canceled(cancel)){
        if(!dispose(ticket,false))return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
        return status(ZIP_STEP_CANCELLED,detail);
    }
    *detail=NULL;return 100U;
}
unsigned int vr_model_upload_draft_feed(vr_model_upload_draft **ticket,
    const unsigned char *chunk,size_t n,const char **detail){
    if(!detail)return 500U;
    *detail="model upload ticket unavailable";
    if(!ticket||!*ticket)return 409U;
    vr_model_upload_draft *t=*ticket;
    if(t->retained)return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
    zip_step step=ZIP_STEP_OK;
    if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
    else if(n&&(!chunk||n>CHUNK_MAX))step=ZIP_STEP_HELD;
    else if((uint64_t)n>ZIP_WIRE_MAX-t->received){
        if(!dispose(ticket,false))return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
        *detail="model zip too large: max 21474836480 bytes";return 413U;
    }else if(n)step=vr_upload_operator_append(t->reservation,chunk,n);
    if(step!=ZIP_STEP_OK){if(!dispose(ticket,step==ZIP_STEP_COMMIT_UNKNOWN))step=ZIP_STEP_COMMIT_UNKNOWN;return status(step,detail);}
    t->received+=(uint64_t)n;*detail=NULL;return 100U;
}
static bool receipt_ok(const zip_receipt *r,const char *name){
    /* Operator must establish exact trusted configured root + installed
     * inode, no-replace commit. This lexical check is additional only. */
    if(!r->committed||!r->path_len||r->path_len>RECEIPT_PATH_MAX||r->bytes>ZIP_OUTPUT_MAX||
       r->path[0]!='/'||r->path[r->path_len]!=0||memchr(r->path,0,r->path_len))return false;
    size_t n=strlen(name);return r->path_len>n&&r->path[r->path_len-n-1U]=='/'&&
      !memcmp(r->path+r->path_len-n,name,n);
}
unsigned int vr_model_upload_draft_finish_evidence(vr_model_upload_draft **ticket,
    bool first_field_complete,char **response,const char **detail,bool *committed){
    if(!response||!detail||!committed)return 500U;
    if(*committed){*detail="model upload install evidence already owned";return 409U;}
    if(*response){*detail="model upload response already owned";return 409U;}
    *detail="model upload ticket unavailable";
    if(!ticket||!*ticket)return 409U;
    vr_model_upload_draft *t=*ticket;
    if(t->retained)return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
    zip_step step=ZIP_STEP_OK;zip_receipt result={0};
    if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
    else if(!first_field_complete){
        if(!dispose(ticket,false))return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
        *detail="invalid input: malformed ZIP upload chunk";return 400U;
    }else step=vr_upload_operator_seal(t->reservation,t->received);
    if(step==ZIP_STEP_OK){
        if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
        else step=vr_upload_operator_extract(t->reservation,&result);
    }
    *committed=result.committed;
    if(step!=ZIP_STEP_OK||!receipt_ok(&result,t->name)){
        if(step==ZIP_STEP_OK)step=ZIP_STEP_COMMIT_UNKNOWN;
        if(!dispose(ticket,step==ZIP_STEP_COMMIT_UNKNOWN))step=ZIP_STEP_COMMIT_UNKNOWN;
        return status(step,detail);
    }
    /* A confirmed install is not rolled back if allocation/disconnect
     * prevents delivering its receipt. Dispose owned upload spool only. */
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=doc?yyjson_mut_obj(doc):NULL;
    bool ok=o&&yyjson_mut_obj_add_strcpy(doc,o,"name",t->name)&&
        yyjson_mut_obj_add_val(doc,o,"path",yyjson_mut_strncpy(doc,result.path,result.path_len))&&
        yyjson_mut_obj_add_uint(doc,o,"size_bytes",result.bytes);
    if(ok){yyjson_mut_doc_set_root(doc,o);*response=yyjson_mut_write(doc,0,NULL);ok=*response!=NULL;}
    yyjson_mut_doc_free(doc);
    if(!dispose(ticket,false)){
        free(*response);*response=NULL;return status(ZIP_STEP_COMMIT_UNKNOWN,detail);
    }
    *detail=ok?NULL:"internal server error";return ok?200U:500U;
}

unsigned int vr_model_upload_draft_finish(vr_model_upload_draft **ticket,
    bool first_field_complete,char **response,const char **detail){
    bool committed=false;
    return vr_model_upload_draft_finish_evidence(ticket,first_field_complete,response,detail,&committed);
}
