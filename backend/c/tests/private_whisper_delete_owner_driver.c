/* Noninstalled future integration driver. A separate root supervisor must
 * provision this exact disposable root in the child's private namespace and
 * send all domain descriptors. Never start this against a deployed root. */
#define _GNU_SOURCE
#include "../src/services/private_whisper_delete_h1.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int descriptor(const char *s){
    if(!s||!*s)return -1;
    for(const char *p=s;*p;++p)if(*p<'0'||*p>'9')return -1;
    errno=0;char *end=NULL;long n=strtol(s,&end,10);
    return errno||!end||*end||n<3||n>INT_MAX?-1:(int)n;
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-whisper-delete-fixture-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *name=root+sizeof(prefix)-1U;
    size_t n=strcspn(name,"/");
    if(n!=6U||strcmp(name+n,"/models"))return false;
    for(size_t i=0;i<n;i++)if(!((name[i]>='A'&&name[i]<='Z')||(name[i]>='a'&&name[i]<='z')||
        (name[i]>='0'&&name[i]<='9')))return false;
    return true;
}
int main(int argc,char **argv){
    const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR"),*token=getenv("VR_WHISPER_FIXTURE_TOKEN");
    if(argc!=3||getuid()==0||geteuid()!=getuid()||getgid()==0||!fixture_root(root)||
       !token||strlen(token)<32U||strlen(token)>4096U)return 2;
    int listener=descriptor(argv[1]),supervisor=descriptor(argv[2]);
    if(listener<0||supervisor<0||listener==supervisor)return 2;
    const vr_config config={.internal_token=token};
    atomic_bool stop=ATOMIC_VAR_INIT(false);
    vr_model_fs_domain *domain=NULL;vr_model_delete_retained *deleted=NULL;vr_error e={0};
    int status=vr_private_whisper_delete_h1_run(listener,&supervisor,&config,&stop,&domain,&deleted,&e);
    if(supervisor>=0&&(close(supervisor)!=0))status=-1;
    if(domain||deleted){
        /* An uncertain owner remains process-owned. The exact trusted
         * supervisor must observe the retained journal/lock before choosing
         * recovery; returning would silently drop the descriptors. */
        fputs("HELD retained model-domain evidence; supervisor recovery required\n",stderr);
        fflush(stderr);
        for(;;)pause();
    }
    if(status){fputs("private Whisper deletion listener stopped or rejected\n",stderr);return 1;}
    return 0;
}
