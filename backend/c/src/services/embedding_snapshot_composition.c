#include "videoroll/embedding_snapshot_composition.h"
#include "videoroll/embedding_manifest_fixture.h"
#include <stdlib.h>
#include <string.h>

#define SNAPSHOT_SIZE_CAP UINT64_C(549755813888)

static vr_snapshot_text t(const char *s){return(vr_snapshot_text){s,strlen(s)};}

static vr_snapshot_request_result request_tuple(const vr_esc_input *in){
    vr_snapshot_request_input x={.typed=true,.embedding_wrapper=true,.prior_wrapper_qualified=true,
        .gate=t("true"),.model=t("fixture/repository"),.force=in->force};
    switch(in->request){
    case VR_ESC_DEFAULT_NAME:break;
    case VR_ESC_EXPLICIT_NAME:x.name=t(" fixture/name ");break;
    case VR_ESC_DISABLED:x.gate=t("false");break;
    case VR_ESC_BAD_NAME:x.name=t("..");break;
    case VR_ESC_BAD_REVISION:x.revision=t("..");break;
    case VR_ESC_EMPTY_MODEL:x.model=t("");break;
    case VR_ESC_BAD_REPO:x.model=t("fixture//repository");break;
    case VR_ESC_WRAPPER_HELD:x.prior_wrapper_qualified=false;break;
    default:return(vr_snapshot_request_result){0};
    }
    return vr_snapshot_request_tuple(&x);
}

/* Inert manifest specimens from the source-tested pure virtual ledger;
 * row names are fictional string tokens, never OS paths. */
static const char *stream(vr_esc_manifest kind,char **ledger){
    const char *manifest=NULL,*chunks=NULL;
    switch(kind){
    case VR_ESC_EMPTY:
        manifest="{\"siblings\":[]}";chunks="[]";break;
    case VR_ESC_NESTED:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture/a\"},{\"rfilename\":\"fixture/b\",\"size\":2}]}";
        chunks="[[1,2],[3]]";break;
    case VR_ESC_CAP:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture-a\"},{\"rfilename\":\"fixture-b\"}]}";
        chunks="[[549755813887],[1]]";break;
    case VR_ESC_MANIFEST_INVALID:
        manifest="{\"siblings\":null}";chunks="[]";break;
    case VR_ESC_BAD_PATH:
        manifest="{\"siblings\":[{\"rfilename\":\"..\"}]}";chunks="[[]]";break;
    case VR_ESC_DECLARED_LIMIT:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture-a\",\"size\":549755813889}]}";
        chunks="[[]]";break;
    case VR_ESC_ACTUAL_LIMIT:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture-a\"}]}";chunks="[[549755813889]]";break;
    case VR_ESC_OVERFLOW:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture-a\"},{\"rfilename\":\"fixture-b\"}]}";
        chunks="[[1],[18446744073709551615]]";break;
    case VR_ESC_COLLISION:
        manifest="{\"siblings\":[{\"rfilename\":\"fixture-a\"},{\"rfilename\":\"fixture-a\"}]}";
        chunks="[[1],[2]]";break;
    default:return "fixture_hold";
    }
    return vr_embedding_manifest_fixture(manifest,strlen(manifest),chunks,strlen(chunks),NULL,ledger);
}

static bool fail(vr_esc_result *r,unsigned status,const char *detail){
    r->status=status;r->detail=detail;return true;
}

bool vr_embedding_snapshot_composition(const vr_esc_input *in,vr_esc_result *r){
    if(!r)return false;
    *r=(vr_esc_result){0};
    if(!in||in->request<VR_ESC_DEFAULT_NAME||in->request>VR_ESC_WRAPPER_HELD||
       in->manifest<VR_ESC_EMPTY||in->manifest>VR_ESC_COLLISION)return false;
    r->tuple=request_tuple(in);
    if(!r->tuple.ready){
        if(!r->tuple.status)return false;
        return fail(r,r->tuple.status,r->tuple.detail);
    }
    r->phases|=1U;
    if(!in->root_ok)return fail(r,500U,"internal server error");
    r->phases|=2U;
    if(!in->probe_ok)return fail(r,500U,"internal server error");
    if(in->prior_exists&&!in->force)return fail(r,502U,"upstream temporarily unavailable");
    /* Actual upstream/config stages are a typed premise, never modeled. */
    if(!in->prior_manifest_qualified)return false;
    r->phases|=4U;
    if(in->manifest==VR_ESC_MANIFEST_INVALID){
        const char *error=stream(in->manifest,&r->ledger);
        free(r->ledger);r->ledger=NULL;
        if(!error||strcmp(error,"manifest_invalid"))return false;
        return fail(r,502U,"upstream temporarily unavailable");
    }
    /* Fixed post-typed count marker > source MAX_FILES. Never allocate that
     * number of synthetic rows or claim parity for the intervening cap. */
    if(in->manifest==VR_ESC_TOO_MANY)return fail(r,413U,"payload too large: Hugging Face model has too many files");
    r->phases|=8U;
    if(!in->stage_ok)return fail(r,500U,"internal server error");
    r->phases|=16U;
    const char *error=stream(in->manifest,&r->ledger);
    unsigned stream_status=0;const char *stream_detail=NULL;
    if(error){
        if(!strcmp(error,"path_invalid")){
            stream_status=400U;stream_detail="invalid input: invalid Hugging Face repository or file path";
        }else if(!strcmp(error,"snapshot_limit")){
            stream_status=413U;stream_detail="payload too large: model snapshot exceeds 512 GiB";
        }else if(!strcmp(error,"size_overflow")){
            stream_status=413U;stream_detail="payload too large: model snapshot size overflow";
        }else if(!strcmp(error,"virtual_collision")){
            stream_status=500U;stream_detail="internal server error";
        }else {free(r->ledger);r->ledger=NULL;return false;}
    }else if(!r->ledger)return false;
    if(!error)r->phases|=32U;
    const vr_model_finalize_virtual_input f={
        .prior_exists=in->prior_exists,.prior_stream_ok=!error,.backup_move_ok=in->backup_ok,
        .stage_move_ok=in->stage_move_ok,.restore_ok=in->restore_ok,.backup_cleanup_ok=in->backup_cleanup_ok,
        .inspect_ok=in->inspect_ok,.stage_cleanup_ok=in->stage_cleanup_ok};
    r->state=vr_model_finalize_virtual(&f);r->has_state=true;
    /* Existing virtual state simulation consumes a failed stream premise for
     * cleanup only. Preserve the original source-proven stream error type. */
    if(error)return fail(r,stream_status,stream_detail);
    if(!r->state.ready)return fail(r,r->state.status,r->state.detail);
    /* Quiescent fixed receipt size marker, not a source dir_bytes cap. */
    if(in->size_marker>SNAPSHOT_SIZE_CAP){free(r->ledger);r->ledger=NULL;return false;}
    r->status=200U;r->path_marker="fixture-destination";r->size_marker=in->size_marker;return true;
}
