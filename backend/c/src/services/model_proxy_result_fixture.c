#include "videoroll/model_proxy_result_fixture.h"

static bool valid_marker(vr_mpr_marker marker) {
    return marker >= VR_MPR_ABSENT && marker <= VR_MPR_PADDED_MARKER;
}

static bool nonempty(vr_mpr_marker marker) {
    return marker == VR_MPR_MARKER || marker == VR_MPR_PADDED_MARKER;
}

bool vr_model_proxy_result_fixture(const vr_mpr_input *input, vr_mpr_result *out) {
    if (!out) return false;
    *out = (vr_mpr_result){0};
    if (!input || !valid_marker(input->url) || !valid_marker(input->request_proxy))
        return false;

    /* Rust default host is known qualified; do not project impossible
     * post-qualification states. Host parsing is deliberately out of scope. */
    const bool selected_url = nonempty(input->url);
    if (!selected_url && !input->host_qualified) return false;

    vr_mpr_result result = {
        .url = selected_url ? "fixture-url-selected" : "fixture-url-default",
        .used_proxy = nonempty(input->request_proxy) ? "fixture-request" : 0
    };
    /* Rust 44–51: never inspect the saved marker or the later outcome here. */
    if (!input->host_qualified) {
        result.error = "model proxy test URL must be an HTTP(S) huggingface.co URL";
        *out = result;
        return true;
    }

    /* Rust 52–66: Some(empty) overrides the saved value; only None falls back.
     * The saved marker has already been projected by the settings view. */
    if (input->request_proxy == VR_MPR_ABSENT) {
        switch (input->saved_proxy) {
        case VR_MPR_SAVED_EMPTY: break;
        case VR_MPR_SAVED_MARKER:
        case VR_MPR_SAVED_PADDED_MARKER:
            result.used_proxy = "fixture-saved";
            break;
        default: return false;
        }
    }

    /* Rust's Duration::as_millis is u128, then min(u64::MAX). No clock. */
    result.elapsed_ms = input->elapsed_hi ? UINT64_MAX : input->elapsed_lo;
    switch (input->outcome) {
    case VR_MPR_HTTP_RESPONSE:
        /* Only representable http::StatusCode specimens are qualified. */
        if (input->status < 100U || input->status > 999U) return false;
        result.has_status = true;
        result.status = (uint16_t)input->status;
        result.ok = result.status < 400U;
        break;
    case VR_MPR_ERROR:
        result.error = "fixture-error";
        break;
    case VR_MPR_EMPTY_ERROR:
        result.error = "";
        break;
    default:
        return false;
    }
    *out = result;
    return true;
}
