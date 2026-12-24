#include "videoroll/sau_login_label_fixture.h"
#include <stddef.h>

int vr_sau_login_label_fixture(vr_sau_login_label_observation observation,
    bool secondary_ok,const char **status,const char **message){
    if(!status||!message)return 500;
    *status=NULL;*message=NULL;
    switch(observation){
    case VR_SAU_LOGIN_LABEL_TIMEOUT:
        *status="failed";*message="login timed out";
        break;
    case VR_SAU_LOGIN_LABEL_CANCELED:
        *status="canceled";*message="login canceled";
        break;
    case VR_SAU_LOGIN_LABEL_STATE_UNAVAILABLE:
        *status="failed";*message="login state unavailable";
        break;
    case VR_SAU_LOGIN_LABEL_OK:
        /* Static hypothetical original label; never a real saved claim. */
        if(secondary_ok){*status="succeeded";*message="login succeeded and account was saved";}
        else {*status="failed";*message="SAU returned missing or invalid storage_state";}
        break;
    case VR_SAU_LOGIN_LABEL_NONZERO:
        *status="failed";*message="SAU login failed";
        break;
    case VR_SAU_LOGIN_LABEL_WAIT_ERROR:
        *status="failed";*message="SAU login process failed";
        break;
    default:return 501;
    }
    return 200;
}
