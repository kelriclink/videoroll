/* Fabricated markers only, no transport or actual ASR. */
#include "videoroll/subtitle_asr_semantic.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#define CAP (1024U*1024U)
static bool tick(yyjson_val *v,double *out){
    if(!yyjson_is_int(v))return false;
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)>67108864U)return false;
    int64_t x=yyjson_is_uint(v)?(int64_t)yyjson_get_uint(v):yyjson_get_sint(v);
    if(x< -67108864||x>67108864)return false;
    *out=(double)x/1024.;return true;
}
static bool probe(yyjson_val *req,yyjson_mut_doc *doc,yyjson_mut_val **result){
    yyjson_val *rows=yyjson_obj_get(req,"words");
    double hard;yyjson_val *chars=yyjson_obj_get(req,"max_chars");
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>VR_SEMANTIC_MAX_WORDS||
       !tick(yyjson_obj_get(req,"hard"),&hard)||!yyjson_is_uint(chars)||yyjson_get_uint(chars)>500)return false;
    vr_semantic_word words[VR_SEMANTIC_MAX_WORDS];size_t n=yyjson_arr_size(rows);
    for(size_t i=0;i<n;i++){
        yyjson_val *r=yyjson_arr_get(rows,i),*t=yyjson_obj_get(r,"text"),*p=yyjson_obj_get(r,"probability");
        if(!yyjson_is_obj(r)||!yyjson_is_str(t)||!tick(yyjson_obj_get(r,"start"),&words[i].start)||
           !tick(yyjson_obj_get(r,"end"),&words[i].end))return false;
        words[i].text=yyjson_get_str(t);words[i].bytes=yyjson_get_len(t);
        words[i].has_probability=p&&!yyjson_is_null(p);words[i].probability=0;
        if(words[i].has_probability&&!tick(p,&words[i].probability))return false;
    }
    vr_semantic_span groups[VR_SEMANTIC_MAX_WORDS];size_t count=0;
    if(!vr_semantic_groups(words,n,hard,(size_t)yyjson_get_uint(chars),groups,&count))return false;
    yyjson_mut_val *arr=yyjson_mut_arr(doc);if(!arr)return false;
    for(size_t i=0;i<count;i++){
        vr_semantic_span g=groups[i];vr_semantic_description x;
        if(!vr_semantic_describe(words+g.lo,g.hi-g.lo,&x))return false;
        yyjson_mut_val *v=yyjson_mut_obj(doc);
        if(!v||!yyjson_mut_obj_add_uint(doc,v,"word_count",g.hi-g.lo)||
           !yyjson_mut_obj_add_real(doc,v,"start",x.start)||!yyjson_mut_obj_add_real(doc,v,"end",x.end)||
           !yyjson_mut_obj_add_val(doc,v,"text",yyjson_mut_strncpy(doc,x.text,x.bytes))||
           !yyjson_mut_obj_add_bool(doc,v,"terminal",x.terminal)||
           !(x.has_confidence?yyjson_mut_obj_add_real(doc,v,"confidence",x.confidence):yyjson_mut_obj_add_null(doc,v,"confidence"))||
           !yyjson_mut_arr_append(arr,v))return false;
    }
    *result=arr;return true;
}
int main(void){
    char *raw=malloc(CAP+1U);if(!raw)return 2;
    size_t n=fread(raw,1,CAP+1U,stdin);if(ferror(stdin)){free(raw);return 2;}
    yyjson_doc *input=n<=CAP?yyjson_read(raw,n,0):NULL;free(raw);
    yyjson_mut_doc *output=yyjson_mut_doc_new(NULL);if(!output){yyjson_doc_free(input);return 2;}
    yyjson_mut_val *root=yyjson_mut_obj(output),*body=NULL;
    bool ok=input&&probe(yyjson_doc_get_root(input),output,&body);
    if(!root||!yyjson_mut_obj_add_int(output,root,"status",ok?200:503)||
       (ok&&!yyjson_mut_obj_add_val(output,root,"body",body))){yyjson_doc_free(input);yyjson_mut_doc_free(output);return 2;}
    yyjson_mut_doc_set_root(output,root);char *line=yyjson_mut_write(output,0,NULL);
    if(line)puts(line);
    bool written=line!=NULL;free(line);yyjson_doc_free(input);yyjson_mut_doc_free(output);return written?0:2;
}
