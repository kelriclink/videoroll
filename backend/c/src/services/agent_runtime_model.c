#include "videoroll/agent_runtime_internal.h"
#include "videoroll/ai_usage.h"
#include "videoroll/model_usage.h"
#include "videoroll/curl_runtime.h"
#include <curl/curl.h>

/* Pricing failure is not a zero-price observation. The telemetry insert
 * remains independent of the authoritative workflow ledger. */
static bool price_for(const vr_agent_runtime *a, yyjson_val *usage, uint64_t *price) {
    vr_error ignore = {0};
    char *raw = NULL, *host = NULL;
    size_t n = 0;
    bool ok = false;
    if (!vr_curl_runtime_init(&ignore))
        return false;
    CURLU *url = curl_url();
    yyjson_doc *d = NULL;
    if (!url || curl_url_set(url, CURLUPART_URL, a->provider->endpoint, 0) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, CURLU_PUNYCODE) != CURLUE_OK ||
        !vr_ai_usage_pricing_json(a->db, &raw, &n, &ignore) || n > 4 * 1024 * 1024)
        goto done;
    d = yyjson_read(raw, n, 0);
    for (char *p = host; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    size_t len = strlen(host);
    const char *name = host;
    if (strstr(host, "cerebras"))
        name = "cerebras";
    else if (len >= 10 && !strcmp(host + len - 10, "openai.com"))
        name = "openai";
    else if (len > 64)
        host[64] = 0;
    ok = d && vr_model_usage_reported_cost(yyjson_doc_get_root(d), name, a->provider->model, usage, price);
done:
    curl_free(host);
    curl_url_cleanup(url);
    free(raw);
    yyjson_doc_free(d);
    return ok;
}
yyjson_doc *vr_agent_call_model(const vr_agent_runtime *a, const vr_agent_run *run, yyjson_mut_val *messages,
                                vr_error *e) {
    if (!a || !a->enabled || !a->provider || !a->provider->model || !a->provider->endpoint ||
        !a->provider->api_type || !a->provider->reasoning_effort || !a->tools.response_json ||
        !yyjson_mut_is_arr(messages)) {
        agent_error(e, VR_ERROR_INVALID_CONFIGURATION, "research provider unavailable");
        return NULL;
    }
    const vr_model_provider *p = a->provider;
    uint64_t output = p->max_output_tokens ? p->max_output_tokens : 1200, remaining = 0;
    if (output > 2500)
        output = 2500;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    vr_model_client *client = NULL;
    vr_model_result injected = {0};
    const vr_model_result *r = &injected;
    yyjson_doc *action = NULL;
    char *body = NULL;
    size_t n = 0;
    vr_error ignore = {0};
    char *history = yyjson_mut_val_write(messages, 0, &n);
    if (!history || !o) {
        agent_oom(e);
        goto done;
    }
    uint64_t input = n + 64;
    if (n > 45000 || (p->context_window && input + output > p->context_window)) {
        agent_unavailable(e, "research prompt exceeds estimated context budget");
        goto done;
    }
    yyjson_mut_doc_set_root(d, o);
    yyjson_mut_val *format = yyjson_mut_obj_add_obj(d, o, "response_format");
    if (!yyjson_mut_obj_add_str(d, format, "type", "json_object") ||
        !yyjson_mut_obj_add_str(d, o, "model", p->model) ||
        !agent_put(d, o, "messages", yyjson_mut_val_mut_copy(d, messages)) ||
        !yyjson_mut_obj_add_real(d, o, "temperature", 0.2) ||
        !yyjson_mut_obj_add_uint(d, o, "max_tokens", output) ||
        !yyjson_mut_obj_add_bool(d, o, "stream", p->agent_stream)) {
        agent_oom(e);
        goto done;
    }
    if (!vr_agent_reserve_model_tokens(a, run, input, output, &remaining, e) ||
        !vr_model_provider_apply_openai_options(p, d, o, e))
        goto done;
    body = yyjson_mut_write(d, 0, &n);
    if (!body) {
        agent_oom(e);
        goto done;
    }
    uint64_t timeout = (p->timeout_seconds && p->timeout_seconds < 180 ? p->timeout_seconds : 180) * 1000;
    if (timeout > remaining)
        timeout = remaining;
    if (a->tools.request) {
        if (!a->tools.request(a->ctx, p, body, n, timeout, &injected, e))
            goto done;
    } else {
        if (!vr_model_client_start_with_accept(p->endpoint, p->api_key, p->api_key_length, body, n,
                                               4 * 1024 * 1024, timeout, p->agent_stream, &client, e))
            goto done;
        r = vr_model_client_result(client);
        while (r->outcome == VR_MODEL_PENDING)
            if (!vr_model_client_poll(client, 100, e))
                goto done;
    }
    (void)vr_model_usage_record(a->db, p->endpoint, p->model, "rag_agent", a->job.task_id, r, &ignore);
    if (r->outcome != VR_MODEL_SUCCESS || !r->envelope) {
        agent_unavailable(e, "RAG Agent provider request failed");
        goto done;
    }
    yyjson_val *envelope = yyjson_doc_get_root(r->envelope), *usage = field(envelope, "usage");
    if (usage) {
        uint64_t price = 0;
        bool priced = price_for(a, usage, &price);
        if (!vr_agent_observe_model_usage(a, run, input + output, usage, priced ? &price : NULL, e))
            goto done;
    }
    action = a->tools.response_json(envelope);
    if (!yyjson_is_obj(yyjson_doc_get_root(action))) {
        yyjson_doc_free(action);
        action = NULL;
        agent_unavailable(e, "RAG Agent reply is not a JSON object");
    }
done:
    yyjson_doc_free(injected.envelope);
    vr_model_client_free(client);
    free(body);
    free(history);
    yyjson_mut_doc_free(d);
    return action;
}
