#include "videoroll/rebuild_virtual_batch.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define LINE_CAP (4U*1024U*1024U)
static vr_embedding_text_span text(yyjson_val *v){return(vr_embedding_text_span){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static vr_embedding_text_span field(yyjson_val *o,const char *k){return text(yyjson_obj_get(o,k));}
static bool flag(yyjson_val *o,const char *k){return yyjson_get_bool(yyjson_obj_get(o,k));}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d),*a=yyjson_obj_get(o,"rows");assert(yyjson_is_arr(a));
        size_t count=yyjson_arr_size(a);vr_rebuild_virtual_row *rows=NULL;
        if(count<=512U){rows=calloc(count?count:1U,sizeof(*rows));assert(rows);}
        for(size_t i=0;rows&&i<count;i++){
            yyjson_val *r=yyjson_arr_get(a,i),*raw=yyjson_obj_get(r,"aliases"),*b=yyjson_obj_get(r,"vector_bits");
            size_t aliases_n=yyjson_arr_size(raw);vr_embedding_text_span *aliases=NULL;vr_embedding_vector *vec=NULL;
            if(aliases_n<=VR_EMBEDDING_TEXT_MAX_ALIASES){aliases=calloc(aliases_n?aliases_n:1U,sizeof(*aliases));assert(aliases);}
            for(size_t j=0;aliases&&j<aliases_n;j++)aliases[j]=text(yyjson_arr_get(raw,j));
            if(yyjson_is_arr(b)){vec=calloc(1U,sizeof(*vec));assert(vec);vec->count=yyjson_arr_size(b);
                if(vec->count<=VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)for(size_t j=0;j<vec->count;j++){
                    uint32_t bits=(uint32_t)yyjson_get_uint(yyjson_arr_get(b,j));memcpy(&vec->values[j],&bits,sizeof(bits));}}
            rows[i]=(vr_rebuild_virtual_row){.id=field(r,"id"),.fields={.kind=field(r,"kind"),.term=field(r,"term"),
                .translation=field(r,"translation"),.domain=field(r,"domain"),.title=field(r,"title"),.content=field(r,"content"),.description=field(r,"description")},
                .aliases=aliases,.alias_count=aliases_n,.outcome=(vr_knowledge_vector_outcome)yyjson_get_int(yyjson_obj_get(r,"outcome")),.vector=vec,
                .savepoint_ok=flag(r,"savepoint_ok"),.update_error=flag(r,"update_error"),.rollback_ok=flag(r,"rollback_ok"),.release_ok=flag(r,"release_ok"),
                .affected=yyjson_get_uint(yyjson_obj_get(r,"affected"))};
        }
        vr_rebuild_virtual_input in={.selected_qualified=flag(o,"selected_qualified"),.load_qualified=flag(o,"load_qualified"),
            .begin_ok=flag(o,"begin_ok"),.commit_ok=flag(o,"commit_ok"),.provider=field(o,"provider"),.model=field(o,"model"),
            .expected_dimensions=yyjson_get_uint(yyjson_obj_get(o,"dims")),.rows=rows,.row_count=count};
        char *s=vr_rebuild_virtual_batch(&in);assert(s);puts(s);free(s);
        for(size_t i=0;rows&&i<count;i++){free((void*)rows[i].aliases);free((void*)rows[i].vector);}free(rows);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
