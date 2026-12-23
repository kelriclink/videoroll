#include "videoroll/sau_config_policy.h"
#include <stdio.h>
#include <string.h>
static const char *optional(const char *s){return s[0]=='N'?NULL:s+1;}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"self")){
        char out[65];vr_sau_login_config cfg;
        const char embedded[]={ 'A',0,'B'};
        const char malformed[]={ (char)0xc0,(char)0x80};
        if(vr_sau_account_name(embedded,sizeof(embedded),out)||
           vr_sau_account_name(malformed,sizeof(malformed),out)||
           vr_sau_account_name("",0,out)||
           vr_sau_account_name("A",1,NULL)||
           vr_sau_login_config_validate(NULL,NULL,NULL,NULL)!=VR_SAU_CONFIG_BAD_DISPLAY_URL||
           vr_sau_login_config_validate(NULL,"\xc0\x80",NULL,&cfg)!=VR_SAU_CONFIG_BAD_DISPLAY_URL)
            return 1;
        return 0;
    }
    if(argc==3&&!strcmp(argv[1],"name")){
        char out[65];
        if(vr_sau_account_name(argv[2],strlen(argv[2]),out))printf("OK\n%s",out);
        else printf("ERR\ninvalid account name");
        return 0;
    }
    if(argc==5&&!strcmp(argv[1],"config")){
        vr_sau_login_config cfg;
        vr_sau_config_result result=vr_sau_login_config_validate(optional(argv[2]),optional(argv[3]),optional(argv[4]),&cfg);
        if(result==VR_SAU_CONFIG_OK)printf("OK\n%.9f\n%s\n%s",cfg.timeout_seconds,cfg.display,cfg.browser_url);
        else if(result==VR_SAU_CONFIG_BAD_TIMEOUT)printf("ERR\nlogin timeout must be 1..3600 seconds");
        else printf("ERR\ninvalid SAU login display or browser URL");
        return 0;
    }
    return 2;
}
