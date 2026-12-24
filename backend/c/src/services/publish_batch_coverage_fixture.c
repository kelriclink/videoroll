#include "videoroll/publish_batch_coverage_fixture.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define RAW_MAX (2U*1024U*1024U)
#define MARKER_MAX 65536U
#define ROW_MAX 512U
#define PER_ROW_MAX 64U
#define PROBE_MAX 1024U

typedef struct {const char *data;size_t length;uint64_t hash;} slot;

static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
static bool depth_ok(yyjson_val *v,unsigned depth){
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!depth_ok(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item)if(!depth_ok(item,depth+1U))return false;
    }
    return true;
}
static yyjson_val *last(yyjson_val *v,const char *key){
    if(!yyjson_is_obj(v))return NULL;
    yyjson_val *k,*item,*r=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(v,i,n,k,item)
        if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),key,len))r=item;
    return r;
}
static bool equal(slot a,slot b){
    return a.length==b.length&&(!a.length||!memcmp(a.data,b.data,a.length));
}
static uint64_t hash_of(const char *s,size_t n){
    uint64_t h=UINT64_C(14695981039346656037);
    for(size_t i=0;i<n;++i){h^=(unsigned char)s[i];h*=UINT64_C(1099511628211);}
    return h;
}
/* Return false only on conservative bounded-probe exhaustion. This is not
 * a lookup of real current batches or platform/account identities. */
static bool insert(slot *set,size_t capacity,slot marker,bool *fresh){
    size_t i=(size_t)marker.hash&(capacity-1U);
    for(size_t probe=0;probe<PROBE_MAX&&probe<capacity;++probe){
        slot *s=&set[i];
        if(!s->data){*s=marker;*fresh=true;return true;}
        if(s->hash==marker.hash&&equal(*s,marker)){*fresh=false;return true;}
        i=(i+1U)&(capacity-1U);
    }
    return false;
}
static bool lit(yyjson_val *v,const char *s){
    size_t n=strlen(s);
    return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
static const char *label(yyjson_val *state){
    if(lit(state,"succeeded"))return "succeeded";
    if(lit(state,"partial_failed"))return "partial_failed";
    if(lit(state,"failed"))return "failed";
    return "active";
}
int vr_publish_batch_coverage_display(vr_publish_batch_coverage_text raw,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    yyjson_doc *in=raw.data&&raw.length&&raw.length<=RAW_MAX?yyjson_read(raw.data,raw.length,0):NULL;
    yyjson_val *rows=in?yyjson_doc_get_root(in):NULL;
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>ROW_MAX||!depth_ok(rows,0)){
        yyjson_doc_free(in);return fail(detail,501,"synthetic coverage outside qualified bounds");
    }
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out?yyjson_mut_arr(out):NULL;
    /* Power-of-two capacity with at most half load for supplied rows. */
    size_t capacity=2U;
    while(capacity<2U*yyjson_arr_size(rows)*PER_ROW_MAX)capacity*=2U;
    slot *set=calloc(capacity,sizeof(*set));
    if(!arr||!set){
        yyjson_mut_doc_free(out);yyjson_doc_free(in);free(set);
        return fail(detail,500,"synthetic coverage display unavailable");
    }
    int status=200;
    const char *message=NULL;
    yyjson_val *row;size_t ordinal,total;
    yyjson_arr_foreach(rows,ordinal,total,row){
        yyjson_val *markers=last(row,"markers");
        if(!yyjson_is_arr(markers)||yyjson_arr_size(markers)>PER_ROW_MAX){
            status=501;message="synthetic marker list outside qualified bounds";goto done;
        }
        if(!yyjson_arr_size(markers))continue; /* historical marker row */
        slot row_markers[PER_ROW_MAX];size_t count=0;
        yyjson_val *marker;size_t i,n;
        yyjson_arr_foreach(markers,i,n,marker){
            if(!yyjson_is_str(marker)||!yyjson_get_len(marker)||yyjson_get_len(marker)>MARKER_MAX){
                status=501;message="synthetic marker outside qualified bounds";goto done;
            }
            slot s={yyjson_get_str(marker),yyjson_get_len(marker),0};
            s.hash=hash_of(s.data,s.length);
            /* Original keys() supplies distinct strings. Hold rather than
             * infer target identities when that typed boundary is not met. */
            for(size_t j=0;j<count;++j)if(s.hash==row_markers[j].hash&&equal(s,row_markers[j])){
                status=501;message="synthetic marker list is not already distinct";goto done;
            }
            row_markers[count++]=s;
        }
        bool is_current=false;
        for(size_t j=0;j<count;++j){
            bool fresh=false;
            if(!insert(set,capacity,row_markers[j],&fresh)){
                status=501;message="synthetic coverage probe budget exceeded";goto done;
            }
            if(fresh)is_current=true; /* never short circuit remaining markers */
        }
        if(is_current){
            yyjson_val *state=last(row,"state");
            if(!yyjson_is_str(state)||yyjson_get_len(state)>MARKER_MAX){
                status=501;message="synthetic display state outside qualified bounds";goto done;
            }
            yyjson_mut_val *item=yyjson_mut_obj(out);
            if(!item||!yyjson_mut_obj_add_uint(out,item,"ordinal",(uint64_t)ordinal)||
                !yyjson_mut_obj_add_str(out,item,"label",label(state))||
                !yyjson_mut_arr_append(arr,item)){
                status=500;message="synthetic coverage display unavailable";goto done;
            }
        }
    }
    yyjson_mut_doc_set_root(out,arr);*json=yyjson_mut_write(out,0,NULL);
    if(!*json){status=500;message="synthetic coverage display unavailable";}
done:
    free(set);yyjson_mut_doc_free(out);yyjson_doc_free(in);
    return status==200?200:fail(detail,status,message);
}
