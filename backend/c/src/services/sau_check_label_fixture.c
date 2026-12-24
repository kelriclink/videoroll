#include "videoroll/sau_check_label_fixture.h"
#include <stddef.h>

int vr_sau_check_label_fixture(vr_sau_check_label_observation observation,
    bool secondary_ok,const char **status,const char **message){
    if(!status||!message)return 500;
    *status=NULL;*message=NULL;
    switch(observation){
    case VR_SAU_LABEL_OBSERVED_OK:
        /* These are original display strings on a fictional outcome, never
         * a claim that any real account or storage state is valid. */
        if(secondary_ok){*status="valid";*message="cookie valid";}
        else {*status="error";*message="SAU returned invalid storage_state";}
        break;
    case VR_SAU_LABEL_OBSERVED_NONZERO:
        *status="invalid";*message="SAU check failed";break;
    case VR_SAU_LABEL_OBSERVED_TIMEOUT:
        *status="invalid";*message="SAU check timed out";break;
    case VR_SAU_LABEL_OBSERVED_WAIT_ERROR:
        *status="error";*message="SAU check process failed";break;
    default:return 501;
    }
    return 200;
}
