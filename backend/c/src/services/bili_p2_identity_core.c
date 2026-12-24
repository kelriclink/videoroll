#include "videoroll/bili_p2_identity_core.h"
#include "videoroll/json.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define OWNER_MAX (2U*1024U*1024U)
#define OUTPUT_MAX (4U*1024U*1024U)
#define TEXT_MAX 65536U

static bool integer(yyjson_val *v,int64_t *out){
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);if(n>INT64_MAX)return false;*out=(int64_t)n;return true;}
    return false;
}
static vr_p2_identity_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_p2_identity_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_p2_identity_text){"",0};
}
/* Qualify opaque Value numbers before canonical clone: the same exact
 * integer/short-decimal family as the prior bounded publication audit core.
 * A valid but unqualified Value is held, never emitted as changed metadata. */
static bool number_ok(const char *s,size_t length){
    size_t i=0,digits=0;bool negative=length&&s[0]=='-',point=false,overflow=false;
    if(negative)i++;
    uint64_t n=0;
    for(;i<length;i++){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!point){point=true;continue;}
        if(c<'0'||c>'9')return false;
        digits++;unsigned digit=(unsigned)(c-'0');
        if(n>(UINT64_MAX-digit)/10U)overflow=true;
        if(!overflow)n=n*10U+digit;
    }
    if(point)return digits<=15U;
    return !overflow&&(!negative||(n>0U&&n<=UINT64_C(9223372036854775808)));
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_raw(v))return number_ok(yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static yyjson_doc *decoded_doc(vr_p2_identity_text raw,bool *malformed){
    *malformed=false;
    if(!raw.data||raw.length>OWNER_MAX)return NULL;
    yyjson_doc *numeric=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if(!numeric){*malformed=true;return NULL;}
    bool ok=qualified(yyjson_doc_get_root(numeric),0);yyjson_doc_free(numeric);
    if(!ok)return NULL;
    vr_error e;vr_json_document *parsed=NULL;
    char *canonical=NULL;size_t n=0;
    yyjson_doc *doc=NULL;
    if(vr_json_parse(raw.data,raw.length,OWNER_MAX,&parsed,&e)&&
       vr_json_write_canonical(parsed,OUTPUT_MAX,&canonical,&n,&e))doc=yyjson_read(canonical,n,0);
    free(canonical);vr_json_document_free(parsed);return doc;
}
static yyjson_val *first_cid(yyjson_val *root){
    yyjson_val *videos=yyjson_obj_get(root,"videos");
    yyjson_val *first=yyjson_is_obj(videos)?yyjson_obj_get(videos,"0"):yyjson_arr_get(videos,0);
    return yyjson_obj_get(first,"cid");
}
static bool text_equal(vr_p2_identity_text a,vr_p2_identity_text b){
    return a.length==b.length&&(!a.length||!memcmp(a.data,b.data,a.length));
}
static bool strict_eq_i64(yyjson_val *v,int64_t expected){int64_t n=0;return integer(v,&n)&&n==expected;}
static bool optional_eq_i64(yyjson_val *v,bool has,int64_t expected){
    int64_t n=0;bool actual=integer(v,&n);return actual==has&&(!has||n==expected);
}
static int historical(yyjson_val *root,const vr_p2_identity_snapshot *s,const char **detail){
    if(!s->has_historical)return 200;
    yyjson_val *bv=yyjson_obj_get(yyjson_obj_get(root,"archive"),"bvid");
    if(!strict_eq_i64(first_cid(root),s->historical_cid)||
       (yyjson_is_str(bv)&&!text_equal(string(bv),s->historical_bvid))){
        *detail="historical P1 owner-side identity mismatch";return 409;
    }
    return 200;
}
static int resumed(yyjson_val *root,const vr_p2_identity_snapshot *s,const char **detail){
    if(!s->operator_evidence.data)return 200;
    bool malformed=false;yyjson_doc *doc=decoded_doc(s->operator_evidence,&malformed);
    if(!doc){
        if(malformed)return 200; /* original serde parse .ok() skips invalid JSON */
        *detail="synthetic operator evidence outside qualified Value bounds";return 501;
    }
    yyjson_val *v=yyjson_doc_get_root(doc);
    int status=200;yyjson_val *kind=yyjson_obj_get(v,"kind");
    if(yyjson_is_str(kind)&&text_equal(string(kind),(vr_p2_identity_text){"resume_uploaded",15})){
        int64_t p1=0;
        if(!strict_eq_i64(yyjson_obj_get(v,"aid"),s->aid)||
           !optional_eq_i64(yyjson_obj_get(v,"p2_cid"),s->has_uploaded,s->uploaded_cid)||
           !integer(yyjson_obj_get(v,"p1_cid"),&p1)||p1<=0||!strict_eq_i64(first_cid(root),p1)){
            *detail="explicit recovery original P1 changed; refusing edit";status=409;
        }
    }
    yyjson_doc_free(doc);return status;
}
static int owned(yyjson_val *root,int64_t aid,bool has_cid,int64_t cid,bool *result,const char **detail){
    if(!strict_eq_i64(yyjson_obj_get(yyjson_obj_get(root,"archive"),"aid"),aid)){
        *detail="owner archive aid mismatch";return 409;
    }
    yyjson_val *videos=yyjson_obj_get(root,"videos");
    if(!yyjson_is_arr(videos)){*detail="owner archive video list missing";return 409;}
    size_t n=yyjson_arr_size(videos);
    if(n==1){*result=false;return 200;}
    if(n==2&&has_cid&&strict_eq_i64(yyjson_obj_get(yyjson_arr_get(videos,1),"cid"),cid)){
        *result=true;return 200;
    }
    *detail="owner archive has unexpected parts; do not overwrite or append P3";return 409;
}
/* Only qualified scalar Option<Value> equality. Missing is not explicit null;
 * floating/aggregate raw values are held rather than assumed identical. */
static bool scalar(yyjson_val *v){
    return !v||yyjson_is_null(v)||yyjson_is_bool(v)||yyjson_is_str(v)||yyjson_is_int(v);
}
static bool same_scalar(yyjson_val *a,yyjson_val *b){
    if(!a||!b)return a==b;
    if(yyjson_is_null(a))return yyjson_is_null(b);
    if(yyjson_is_bool(a))return yyjson_is_bool(b)&&yyjson_get_bool(a)==yyjson_get_bool(b);
    if(yyjson_is_str(a))return yyjson_is_str(b)&&text_equal(string(a),string(b));
    if(!yyjson_is_int(b))return false;
    int64_t x=0,y=0;bool sx=integer(a,&x),sy=integer(b,&y);
    if(sx||sy)return sx&&sy&&x==y;
    return yyjson_get_uint(a)==yyjson_get_uint(b);
}
static int compare_previous(yyjson_val *root,vr_p2_identity_text previous,bool *equal,const char **detail){
    bool malformed=false;yyjson_doc *doc=decoded_doc(previous,&malformed);
    if(!doc){*detail="synthetic previous Value outside qualified bounds";return 501;}
    yyjson_val *a=first_cid(root),*b=first_cid(yyjson_doc_get_root(doc));
    if(!scalar(a)||!scalar(b)){
        yyjson_doc_free(doc);*detail="synthetic P1 Value equality outside qualified scalar bounds";return 501;
    }
    *equal=same_scalar(a,b);yyjson_doc_free(doc);return 200;
}
int vr_bili_p2_identity_read(vr_p2_identity_mode mode,vr_p2_identity_text current,
    vr_p2_identity_text previous,const vr_p2_identity_snapshot *s,bool *result,const char **detail){
    if(!s||!result||!detail)return 500;
    *result=false;*detail=NULL;
    if(mode!=VR_P2_INITIAL&&mode!=VR_P2_SECOND&&mode!=VR_P2_AFTER){
        *detail="synthetic identity mode outside qualified bounds";return 501;
    }
    if(s->has_historical&&(!s->historical_bvid.data||s->historical_bvid.length>TEXT_MAX)){
        *detail="synthetic historical identity outside qualified bounds";return 501;
    }
    bool malformed=false;yyjson_doc *doc=decoded_doc(current,&malformed);
    if(!doc){*detail="synthetic current Value outside qualified bounds";return 501;}
    yyjson_val *root=yyjson_doc_get_root(doc);
    int status=historical(root,s,detail);
    if(mode==VR_P2_AFTER){
        if(status!=200){status=200;*detail=NULL;goto done;}
        bool has_second=false;
        status=owned(root,s->aid,true,s->new_cid,&has_second,detail);
        if(status!=200||!has_second){status=200;*detail=NULL;goto done;}
        status=compare_previous(root,previous,result,detail);goto done;
    }
    if(status!=200)goto done;
    status=resumed(root,s,detail);if(status!=200)goto done;
    if(mode==VR_P2_SECOND){
        bool equal=false;status=compare_previous(root,previous,&equal,detail);if(status!=200)goto done;
        if(!equal){status=409;*detail="original P1 changed during append";goto done;}
    }
    status=owned(root,s->aid,mode==VR_P2_INITIAL?s->has_uploaded:true,
        mode==VR_P2_INITIAL?s->uploaded_cid:s->new_cid,result,detail);
done:
    yyjson_doc_free(doc);return status;
}
