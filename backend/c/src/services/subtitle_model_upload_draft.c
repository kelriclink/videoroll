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

/* Fixed operation types only. The operator lives behind a trusted owning
 * worker, never receives arbitrary paths, and does not receive a client
 * file name (it can only reserve a qualified model name in the configured
 * Whisper root). No operator implementation supplied. */
typedef enum {
    ZIP_STEP_OK,ZIP_STEP_EXISTS,ZIP_STEP_INVALID,ZIP_STEP_LIMIT,
    ZIP_STEP_CANCELLED,ZIP_STEP_IO,ZIP_STEP_HELD,ZIP_STEP_COMMIT_UNKNOWN
} zip_step;
typedef struct zip_reservation zip_reservation;
typedef struct {
    char path[RECEIPT_PATH_MAX+1U];size_t path_len;
    uint64_t bytes;bool committed;
} zip_receipt;
typedef struct {
    /* Verify pinned root, safe one-component name, no current model leaf,
     * create_new owned spool + stage, persistent owner identity. Only
     * return a reservation on success; uncertainty retained by operator. */
    zip_step (*reserve)(const char name[65],const atomic_bool *,zip_reservation **);
    /* All-or-error chunk append under same inode, no partial retry, cancel
     * bounded. On error do not claim accepted bytes. */
    zip_step (*append)(zip_reservation *,const unsigned char *,size_t,const atomic_bool *);
    /* Complete exact wire bytes, flush/fsync, pin immutable spool revision.
     * Reject if descriptor identity/length changed. */
    zip_step (*seal)(zip_reservation *,uint64_t,const atomic_bool *);
    /* Two-pass central-directory qualification, ≤100k entries, declared
     * and actual cumulative non-directory bytes≤40GiB, raw names (NUL,
     * Unicode/ZIP64 extras), normalized slash/path/dir and symlink guards,
     * supported codecs + exact decompressed CRC/length. Extract only within
     * new same-mount private stage; commit by no-replace atomic directory
     * install, fsync. Return typed receipt only if commit confirmed.
     * Existing destination is never deleted/replaced. */
    zip_step (*extract_install)(zip_reservation *,unsigned int,uint64_t,
        const atomic_bool *,zip_receipt *);
    /* Consume exact owned spool/stage once; committed/unknown destination
     * never touched. Unknown commit leaves evidence, no destructive retry. */
    void (*release)(zip_reservation *,bool retain_evidence);
} zip_operator;
static bool upload_authority(void){return false;}
static const zip_operator *qualified_operator(void){return NULL;}
struct vr_model_upload_draft {
    const zip_operator *op;zip_reservation *reservation;
    const atomic_bool *cancel;uint64_t received;char name[65];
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
static void dispose(vr_model_upload_draft **ticket,bool retain){
    if(!ticket||!*ticket)return;
    vr_model_upload_draft *t=*ticket;*ticket=NULL;
    if(t->reservation){
        zip_reservation *r=t->reservation;t->reservation=NULL;
        t->op->release(r,retain);
    }
    free(t);
}
void vr_model_upload_draft_abort(vr_model_upload_draft **ticket){dispose(ticket,false);}

unsigned int vr_model_upload_draft_begin(const vr_model_upload_admission *a,
    const atomic_bool *cancel,vr_model_upload_draft **ticket,const char **detail){
    if(!ticket||!detail)return 500U;
    if(*ticket){*detail="model upload ticket already exists";return 409U;}
    /* Standalone and browser gateway writes are deliberately disabled at
     * source boundary, before caller-controlled facts or real operations. */
    *detail="C model upload is not enabled";
    if(!upload_authority())return 501U;
    const zip_operator *op=qualified_operator();
    if(!op||!op->reserve||!op->append||!op->seal||!op->extract_install||!op->release)return 501U;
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
    t->op=op;t->cancel=cancel;memcpy(t->name,qualified,strlen(qualified)+1U);
    zip_step step=op->reserve(t->name,cancel,&t->reservation);
    if(step!=ZIP_STEP_OK||!t->reservation){
        /* Contract is success-only reservation; anomalous receipt retains. */
        *ticket=t;dispose(ticket,t->reservation!=NULL||step==ZIP_STEP_COMMIT_UNKNOWN||step==ZIP_STEP_HELD);
        return status(step==ZIP_STEP_OK?ZIP_STEP_HELD:step,detail);
    }
    *ticket=t;
    if(canceled(cancel)){dispose(ticket,false);return status(ZIP_STEP_CANCELLED,detail);}
    *detail=NULL;return 100U;
}
unsigned int vr_model_upload_draft_feed(vr_model_upload_draft **ticket,
    const unsigned char *chunk,size_t n,const char **detail){
    if(!detail)return 500U;
    *detail="model upload ticket unavailable";
    if(!ticket||!*ticket)return 409U;
    vr_model_upload_draft *t=*ticket;
    zip_step step=ZIP_STEP_OK;
    if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
    else if(n&&(!chunk||n>CHUNK_MAX))step=ZIP_STEP_HELD;
    else if((uint64_t)n>ZIP_WIRE_MAX-t->received){
        dispose(ticket,false);*detail="model zip too large: max 21474836480 bytes";return 413U;
    }else if(n)step=t->op->append(t->reservation,chunk,n,t->cancel);
    if(step!=ZIP_STEP_OK){dispose(ticket,step==ZIP_STEP_HELD||step==ZIP_STEP_COMMIT_UNKNOWN);return status(step,detail);}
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
unsigned int vr_model_upload_draft_finish(vr_model_upload_draft **ticket,
    bool first_field_complete,char **response,const char **detail){
    if(!response||!detail)return 500U;
    *response=NULL;*detail="model upload ticket unavailable";
    if(!ticket||!*ticket)return 409U;
    vr_model_upload_draft *t=*ticket;zip_step step=ZIP_STEP_OK;zip_receipt result={0};
    if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
    else if(!first_field_complete){
        dispose(ticket,false);*detail="invalid input: malformed ZIP upload chunk";return 400U;
    }else step=t->op->seal(t->reservation,t->received,t->cancel);
    if(step==ZIP_STEP_OK){
        if(canceled(t->cancel))step=ZIP_STEP_CANCELLED;
        else step=t->op->extract_install(t->reservation,ZIP_MEMBER_MAX,ZIP_OUTPUT_MAX,t->cancel,&result);
    }
    if(step!=ZIP_STEP_OK||!receipt_ok(&result,t->name)){
        if(step==ZIP_STEP_OK)step=ZIP_STEP_COMMIT_UNKNOWN;
        dispose(ticket,result.committed||step==ZIP_STEP_COMMIT_UNKNOWN||step==ZIP_STEP_HELD);
        return status(step,detail);
    }
    /* A confirmed install is not rolled back if allocation/disconnect
     * prevents delivering its receipt. Dispose owned upload spool only. */
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=doc?yyjson_mut_obj(doc):NULL;
    bool ok=o&&yyjson_mut_obj_add_strcpy(doc,o,"name",t->name)&&
        yyjson_mut_obj_add_val(doc,o,"path",yyjson_mut_strncpy(doc,result.path,result.path_len))&&
        yyjson_mut_obj_add_uint(doc,o,"size_bytes",result.bytes);
    if(ok){yyjson_mut_doc_set_root(doc,o);*response=yyjson_mut_write(doc,0,NULL);ok=*response!=NULL;}
    yyjson_mut_doc_free(doc);dispose(ticket,false);
    *detail=ok?NULL:"internal server error";return ok?200U:500U;
}
