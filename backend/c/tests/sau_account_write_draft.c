#include "videoroll/sau_account_write_draft.h"
#include "videoroll/crypto.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    char *body=NULL;
    assert(vr_sau_native_recheck_draft(NULL,false,NULL,NULL,NULL,&body)==409U);free(body);
    assert(vr_sau_proxy_check_draft(NULL,false,NULL,NULL,&body)==409U);free(body);
    static const char raw[]="{\"cookies\":[]}";
    char *secret=NULL;size_t len=0;
    assert(vr_sau_account_write_secret((const unsigned char*)raw,strlen(raw),&secret,&len)==VR_SAU_CANONICAL_OK);
    assert(!strcmp(secret,"dbplain:v1:{\"cookies\":[],\"origins\":[]}"));
    vr_crypto_clear(secret,len+1U);free(secret);
    static const char multipart[]="--b99\r\nContent-Disposition: form-data; name=\"account_name\"\r\n\r\nfixture\r\n"
      "--b99\r\nContent-Disposition: form-data; name=\"file\"; filename=\"ignored.json\"\r\n\r\n{\"cookies\":[]}\r\n--b99--\r\n";
    vr_sau_import_fields_draft fields;
    assert(vr_sau_parse_import_fields_draft("b99",multipart,strlen(multipart),NULL,&fields)==200);
    assert(fields.name_len==7U&&!memcmp(fields.name,"fixture",7U)&&fields.file_len==strlen(raw)&&!memcmp(fields.file,raw,strlen(raw)));
    return 0;
}
