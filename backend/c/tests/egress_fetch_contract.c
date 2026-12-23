#include "videoroll/egress_fetch_contract.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    bool safe=argc==2&&!strcmp(argv[1],"--safe");
    if(argc!=1&&!safe)return 2;
    char input[32769];size_t n=fread(input,1,sizeof(input),stdin);
    if(ferror(stdin))return 2;
    vr_egress_fetch_payload p;vr_egress_fetch_error error;
    bool ok=vr_egress_fetch_parse(input,n,&p,&error);
    if(ok&&safe)vr_egress_fetch_safe_headers(&p);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;
    if(!root){yyjson_mut_doc_free(d);vr_egress_fetch_clear(&p);return 2;}
    yyjson_mut_doc_set_root(d,root);
    bool made;
    if(!ok)made=yyjson_mut_obj_add_uint(d,root,"status",error.status)&&yyjson_mut_obj_add_str(d,root,"detail",error.detail);
    else{
        yyjson_mut_val *h=yyjson_mut_obj(d);
        made=h&&yyjson_mut_obj_add_uint(d,root,"status",200U)&&
            yyjson_mut_obj_add_strn(d,root,"url",p.url,p.url_len)&&yyjson_mut_obj_add_real(d,root,"timeout",p.timeout)&&
            yyjson_mut_obj_add_uint(d,root,"max_bytes",p.max_bytes)&&yyjson_mut_obj_add_uint(d,root,"redirects",p.redirects)&&
            yyjson_mut_obj_add_val(d,root,"headers",h);
        for(size_t i=0;i<p.count&&made;++i)made=yyjson_mut_obj_add_str(d,h,p.fields[i].name,p.fields[i].value);
    }
    char *out=made?yyjson_mut_write(d,0,NULL):NULL;
    bool success=out!=NULL;
    if(out)puts(out);
    free(out);yyjson_mut_doc_free(d);vr_egress_fetch_clear(&p);return success?0:2;
}
