static bool subtitle_model_upload_route(const vr_route_contract *route) {
    return !strcmp(route->service, "subtitle_service") && !strcmp(route->method, "POST") &&
        !strcmp(route->handler, "upload_whisper_model");
}

static int subtitle_model_upload_admit(struct lws *wsi, vr_http_session *session,
                                       vr_http_context *context) {
    char raw[VR_HTTP_HEADER_CAPACITY] = {0};
    char name[65], boundary[71], content_type[VR_HTTP_HEADER_CAPACITY];
    int fields = 0;
    for (int index = 0;; ++index) {
        char fragment[VR_HTTP_HEADER_CAPACITY];
        int n = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment), WSI_TOKEN_HTTP_URI_ARGS, index);
        if (n < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0) fields = -1;
            break;
        }
        if (n == 4 && !memcmp(fragment, "name", 4U)) {
            raw[0] = 0;
            if (++fields > 1) break;
        } else if (n >= 5 && !memcmp(fragment, "name=", 5U)) {
            if (memchr(fragment + 5, 0, (size_t)n - 5U) || ++fields > 1) { fields = -1; break; }
            memcpy(raw, fragment + 5, (size_t)n - 5U);
            raw[n - 5] = 0;
        }
    }
    if (fields != 1)
        return queue_response_with_type(wsi, session, 400U, "Failed to deserialize query string",
                                        "text/plain; charset=utf-8", NULL, NULL);
    if (!first_strict_content_type(wsi, content_type) ||
        !vr_dictionary_import_boundary(content_type, boundary))
        return queue_response_with_type(wsi, session, 400U, "Invalid `boundary` for `multipart/form-data` request",
                                        "text/plain; charset=utf-8", NULL, NULL);
    if (!vr_model_upload_name(raw, name))
        return queue_render_management_detail(wsi, session, 400U, "invalid input: invalid model name");
    if (!vr_model_upload_enabled())
        return queue_render_management_detail(wsi, session, 409U, "conflict: V1 model upload disabled");
    char length[32];
    int n = lws_hdr_copy(wsi, length, (int)sizeof(length), WSI_TOKEN_HTTP_CONTENT_LENGTH);
    if (n <= 0 || lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH, 1) > 0 ||
        lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING) > 0)
        return queue_render_management_detail(wsi, session, 400U, "invalid input: model upload requires unambiguous Content-Length");
    uint64_t bytes = 0;
    for (int i = 0; i < n; ++i) {
        if (length[i] < '0' || length[i] > '9')
            return queue_render_management_detail(wsi, session, 400U, "invalid input: invalid Content-Length");
        unsigned digit = (unsigned)(length[i] - '0');
        if (bytes > (VR_MODEL_MULTIPART_MAX - digit) / 10U)
            return queue_render_management_detail(wsi, session, 413U, "payload too large: model zip too large: max 21474836480 bytes");
        bytes = bytes * 10U + digit;
    }
    if (!bytes) return queue_render_management_detail(wsi, session, 400U, "invalid input: malformed model multipart");
    int64_t now = bili_http_now_ms();
    if (now < 0) return queue_render_management_detail(wsi, session, 500U, "internal server error");
    int status = vr_model_upload_stream_start(&context->model_upload_inflight, name, boundary,
                                              bytes, &session->model_upload_stream);
    if (status != 100)
        return queue_render_management_detail(wsi, session, (unsigned)status,
            status == 503 ? "model upload worker busy" : "internal server error");
    session->wait_for_body = true;
    session->model_upload_deadline_ms = now + 3600000;
    lws_set_timeout(wsi, PENDING_TIMEOUT_HTTP_CONTENT, 3600);
    lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
    return 0;
}

static int subtitle_model_upload_feed(struct lws *wsi, vr_http_session *session, const void *input, size_t n) {
    bool pause;
    int status = vr_model_upload_stream_feed(session->model_upload_stream, input, n, &pause);
    if (status != 100) {
        vr_model_upload_stream_cancel(&session->model_upload_stream);
        return queue_render_management_detail(wsi, session, (unsigned)status,
            status == 400 ? "invalid input: invalid content length" : "model upload input buffer unavailable");
    }
    if (pause && !session->model_upload_rx_paused) {
        session->model_upload_rx_paused = true;
        if (lws_rx_flow_control(wsi, 0) < 0) return -1;
    }
    return 0;
}

static int subtitle_model_upload_complete(struct lws *wsi, vr_http_session *session) {
    if (session->model_upload_body_complete) return 0;
    if (!vr_model_upload_stream_finish(session->model_upload_stream)) {
        vr_model_upload_stream_cancel(&session->model_upload_stream);
        return queue_render_management_detail(wsi, session, 400U, "invalid input: malformed ZIP upload chunk");
    }
    session->model_upload_body_complete = true;
    int64_t now = bili_http_now_ms();
    if (now < 0) return -1;
    session->model_upload_deadline_ms = now + 3600000;
    lws_set_timeout(wsi, PENDING_TIMEOUT_USER_OK, 3600);
    lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
    return 0;
}

static int subtitle_model_upload_poll(struct lws *wsi, vr_http_session *session) {
    const char *body, *detail;
    unsigned status;
    if (vr_model_upload_stream_result(session->model_upload_stream, &status, &body, &detail)) {
        int rc = body ? queue_response(wsi, session, status, body) :
            queue_render_management_detail(wsi, session, status, detail ? detail : "internal server error");
        vr_model_upload_stream_cancel(&session->model_upload_stream);
        if (!rc && session->model_upload_rx_paused && session->model_upload_body_complete) {
            session->model_upload_rx_paused = false;
            if (lws_rx_flow_control(wsi, 1) < 0) return -1;
        }
        return rc;
    }
    int64_t now = bili_http_now_ms();
    if (now < 0 || now >= session->model_upload_deadline_ms) return -1;
    if (session->model_upload_rx_paused && !session->model_upload_body_complete &&
        vr_model_upload_stream_low_water(session->model_upload_stream)) {
        session->model_upload_rx_paused = false;
        if (lws_rx_flow_control(wsi, 1) < 0) return -1;
    }
    lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
    return 0;
}
