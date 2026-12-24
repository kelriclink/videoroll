#include "videoroll/subtitle_job_receipt_fixture.h"
#include <stdio.h>
#include <string.h>
/* These are purely fictional already-qualified receipt states. They do not
 * imply that every combination can be reached through the real scheduler. */
static const char *const states[]={"pending","awaiting","running","succeeded","failed",
    "unknown","canceled","paused","","fixture-other","queued"};
static const char fixture_uuid[]="00000000-0000-4000-8000-000000000001";
enum {NORMAL,SELECTIVE,MANUAL,LEGACY};
bool vr_subtitle_job_receipt_fixture(const vr_subtitle_job_receipt_fixture_input *in,
                                     yyjson_mut_doc **out){
    if(!out)return false;
    *out=NULL;
    if(!in||in->mode>LEGACY||in->state>=sizeof(states)/sizeof(states[0]))return false;
    /* Missing early legacy receipt falls through to further original work,
     * outside this projection. A decoded non-active legacy status violates
     * the original WHERE filter and is deliberately held. */
    if(in->mode==LEGACY&&(!in->present||(in->state_decodes&&in->state!=2&&in->state!=10)))return false;
    const char *state=states[in->state],*result=state,*reads[2]={0};
    size_t nreads=0;
    unsigned status=200;
    const char *diagnostic=NULL,*detail=NULL;
    char msg[128],public_msg[160];
    if(!in->present){
        status=502;
        diagnostic=in->mode==NORMAL?"native subtitle stage not durably queued":
            in->mode==SELECTIVE?"selective subtitle stage not queued":"new V2 workflow has no stage job";
    }else if(in->mode==MANUAL||in->mode==LEGACY){
        reads[nreads++]="id";
        if(!in->id_decodes){status=500;diagnostic="fixture decode";}
        else{
            reads[nreads++]="state";
            if(!in->state_decodes){status=500;diagnostic="fixture decode";}
        }
    }else{
        reads[nreads++]="state";
        if(!in->state_decodes){status=500;diagnostic="fixture decode";}
        else{
            if(in->state==0||in->state==1)result="queued";
            else if(in->state==2||in->state==3||(in->mode==NORMAL&&in->state==4))result=state;
            else{
                status=409;
                if(in->mode==NORMAL)diagnostic=in->state==5?
                    "subtitle result is uncertain; do not reschedule":"native subtitle stage is not schedulable";
                else{
                    int n=snprintf(msg,sizeof(msg),"subtitle stage state %s not ready",state);
                    if(n<0||(size_t)n>=sizeof(msg))return false;
                    diagnostic=msg;
                }
            }
            if(status==200){
                reads[nreads++]="id";
                if(!in->id_decodes){status=500;diagnostic="fixture decode";}
            }
        }
    }
    if(status==500)detail="internal server error";
    else if(status==502)detail="upstream temporarily unavailable";
    else if(status==409){
        int n=snprintf(public_msg,sizeof(public_msg),"conflict: %s",diagnostic);
        if(n<0||(size_t)n>=sizeof(public_msg))return false;
        detail=public_msg;
    }
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL,*body=d?yyjson_mut_obj(d):NULL;
    yyjson_mut_val *steps=d?yyjson_mut_arr(d):NULL;
    bool ok=root&&body&&steps&&yyjson_mut_obj_add_uint(d,root,"status",status)&&
        yyjson_mut_obj_add_val(d,root,"reads",steps)&&
        yyjson_mut_obj_add_val(d,root,"body",body)&&
        (diagnostic?yyjson_mut_obj_add_strcpy(d,root,"diagnostic",diagnostic):yyjson_mut_obj_add_null(d,root,"diagnostic"));
    if(ok)ok=status==200?
        yyjson_mut_obj_add_str(d,body,"job_id",fixture_uuid)&&yyjson_mut_obj_add_str(d,body,"status",result):
        yyjson_mut_obj_add_strcpy(d,body,"detail",detail);
    for(size_t i=0;ok&&i<nreads;i++)ok=yyjson_mut_arr_add_str(d,steps,reads[i]);
    if(!ok){yyjson_mut_doc_free(d);return false;}
    yyjson_mut_doc_set_root(d,root);*out=d;return true;
}
