#include "videoroll/catalog_virtual_receipts.h"
#include "yyjson.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line,vr_cvr_input *in,vr_cvr_chunk chunks[8]){
    yyjson_doc *d=yyjson_read(line,strlen(line),0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d);
    bool ok=yyjson_is_arr(root)&&yyjson_arr_size(root)==6U;
    yyjson_val *send=ok?yyjson_arr_get(root,0):NULL,*status=ok?yyjson_arr_get(root,1):NULL;
    yyjson_val *present=ok?yyjson_arr_get(root,2):NULL,*len=ok?yyjson_arr_get(root,3):NULL;
    yyjson_val *rows=ok?yyjson_arr_get(root,4):NULL,*body=ok?yyjson_arr_get(root,5):NULL;
    ok=ok&&yyjson_is_bool(send)&&yyjson_is_uint(status)&&yyjson_is_bool(present)&&yyjson_is_uint(len)&&
       yyjson_is_arr(rows)&&yyjson_arr_size(rows)<=8U&&yyjson_is_uint(body)&&yyjson_get_uint(body)<=VR_CVR_EMPTY_RAW;
    if(ok)*in=(vr_cvr_input){yyjson_get_bool(send),yyjson_get_bool(present),yyjson_get_uint(status),
        yyjson_get_uint(len),chunks,yyjson_arr_size(rows),(vr_cvr_body)yyjson_get_uint(body)};
    for(size_t i=0;ok&&i<in->chunk_count;++i){
        yyjson_val *row=yyjson_arr_get(rows,i);
        ok=yyjson_is_arr(row)&&yyjson_arr_size(row)==2U;
        yyjson_val *read=ok?yyjson_arr_get(row,0):NULL,*size=ok?yyjson_arr_get(row,1):NULL;
        ok=ok&&yyjson_is_bool(read)&&yyjson_is_uint(size);
        if(ok)chunks[i]=(vr_cvr_chunk){yyjson_get_bool(read),yyjson_get_uint(size)};
    }
    yyjson_doc_free(d);return ok;
}
int main(void){
    char line[512];
    while(fgets(line,sizeof(line),stdin)){
        if(!strchr(line,'\n')&&!feof(stdin))return 2;
        vr_cvr_input in;vr_cvr_chunk chunks[8];vr_cvr_result r;
        if(!parse(line,&in,chunks)||!vr_catalog_virtual_receipts(&in,&r)){
            if(puts("HOLD")<0)return 2;
        }else{
            int n=printf("{\"consumed\":%zu,\"filled\":%" PRIu64 ",\"parsed\":%s,\"status\":%u,\"body\":%s}\n",
                r.consumed,r.filled,r.parsed?"true":"false",r.status,r.body);
            free(r.body);if(n<0)return 2;
        }
    }
    return ferror(stdin)?2:0;
}
