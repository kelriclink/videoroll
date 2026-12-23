#include "videoroll/egress_fetch_validate_only.h"
#include <stdio.h>
int main(void){
    char raw[32769];size_t n=fread(raw,1,sizeof(raw),stdin);
    if(ferror(stdin))return 2;
    vr_egress_fetch_error e=vr_egress_fetch_validate_only(raw,n);
    printf("{\"status\":%u,\"detail\":\"%s\"}\n",e.status,e.detail);
    return 0;
}
