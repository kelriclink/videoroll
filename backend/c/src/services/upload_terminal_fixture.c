#include "videoroll/upload_terminal_fixture.h"
#include <string.h>

#define MAX_WIRE (UINT64_C(20)*1024U*1024U*1024U)
#define MAX_SYNTHETIC_SIZE (UINT64_C(40)*1024U*1024U*1024U)

static vr_upload_text text(const char *s){return (vr_upload_text){s,strlen(s)};}

static vr_upload_wire_result wire_case(vr_ut_wire_case scenario) {
    vr_upload_chunk chunks[2]={{false,3,true},{false,4,true}};
    vr_upload_wire_input w={
        .name=text(" fixture-model "),.gate=text("true"),.field_name=text("file"),
        .filename=text("fixture.zip"),.first=VR_UPLOAD_FIRST_PRESENT,
        .root_ok=true,.dest_probe_ok=true,.dest_exists=false,.temp_open_ok=true,
        .chunks=chunks,.chunk_count=2,.flush_ok=true,.sync_ok=true
    };
    switch(scenario){
    case VR_UT_OK:break;
    case VR_UT_INVALID_NAME:w.name=text(" ");break;
    case VR_UT_DISABLED:w.gate=text("false");break;
    case VR_UT_FIELD_ERROR:w.first=VR_UPLOAD_FIRST_ERROR;break;
    case VR_UT_NO_FIELD:w.first=VR_UPLOAD_FIRST_MISSING;break;
    case VR_UT_WRONG_FIELD:w.field_name=text("fixture-field");break;
    case VR_UT_NOT_ZIP:w.filename=text("fixture.other");break;
    case VR_UT_ROOT_ERROR:w.root_ok=false;break;
    case VR_UT_PROBE_ERROR:w.dest_probe_ok=false;break;
    case VR_UT_EXISTS:w.dest_exists=true;break;
    case VR_UT_OPEN_ERROR:w.temp_open_ok=false;break;
    case VR_UT_CHUNK_ERROR:chunks[1].malformed=true;break;
    case VR_UT_SIZE_LIMIT:chunks[0].size=MAX_WIRE;chunks[1].size=1;break;
    case VR_UT_SIZE_OVERFLOW:chunks[0].size=3;chunks[1].size=UINT64_MAX;break;
    case VR_UT_WRITE_ERROR:chunks[1].write_ok=false;break;
    case VR_UT_FLUSH_ERROR:w.flush_ok=false;break;
    case VR_UT_SYNC_ERROR:w.sync_ok=false;break;
    case VR_UT_NO_CHUNKS:w.chunk_count=0;break;
    case VR_UT_MAX_WIRE:chunks[0].size=MAX_WIRE-1U;chunks[1].size=1;break;
    default:return (vr_upload_wire_result){0};
    }
    return vr_whisper_upload_wire(&w);
}

bool vr_upload_terminal_fixture(const vr_ut_input *input,vr_ut_result *out) {
    if (!out) return false;
    *out=(vr_ut_result){0};
    if (!input || input->wire<VR_UT_OK || input->wire>VR_UT_MAX_WIRE ||
        input->extraction<VR_UT_EXTRACT_OK || input->extraction>VR_UT_JOIN_ERROR)
        return false;
    vr_ut_result r={0};
    r.wire=wire_case(input->wire);
    if (!r.wire.ready && r.wire.status==0U) return false;
    /* Rust's outer closure begins just before hypothetical temp-open (wire
     * bit 4), and cleanup is attempted even when temp-open itself fails. */
    if ((r.wire.attempts&4U)!=0U) r.terminal_attempts|=2U;
    (void)input->cleanup_ok; /* cleanup result never changes the receipt */
    if (!r.wire.ready) {
        r.status=r.wire.status;
        r.detail=r.wire.detail;
        *out=r;
        return true;
    }
    /* Virtual join/receipt evaluation only; no actual blocking/extraction.
     * Join failure does not establish whether anything happened inside. */
    r.terminal_attempts|=1U;
    switch(input->extraction){
    case VR_UT_EXTRACT_OK:
        /* Bounded quiescent successful fixture marker, not a source-side
         * dir_bytes cap or claim that the filesystem was inspected. */
        if (input->size_marker>MAX_SYNTHETIC_SIZE) return false;
        r.status=200U;
        r.path_marker="fixture-destination";
        r.size_marker=input->size_marker;
        break;
    case VR_UT_EXTRACT_EXISTS:
        r.status=400U;r.detail="invalid input: model already exists; delete it first";break;
    case VR_UT_EXTRACT_INVALID:
        r.status=400U;r.detail="invalid input: zip contains symbolic link";break;
    case VR_UT_EXTRACT_ENTRY_LIMIT:
        r.status=413U;r.detail="payload too large: zip contains too many entries (max 100000)";break;
    case VR_UT_EXTRACT_EXPECTED_LIMIT:
        r.status=413U;r.detail="payload too large: zip uncompressed size too large (max 42949672960 bytes)";break;
    case VR_UT_EXTRACT_ACTUAL_LIMIT:
        r.status=413U;r.detail="payload too large: zip uncompressed size too large";break;
    case VR_UT_EXTRACT_IO:
        r.status=500U;r.detail="internal server error";break;
    case VR_UT_JOIN_ERROR:
        r.status=502U;r.detail="upstream temporarily unavailable";break;
    default:return false;
    }
    *out=r;
    return true;
}
