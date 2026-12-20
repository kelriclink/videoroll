#include "videoroll/contracts.h"

#include <string.h>

static bool segment_is_parameter(const char *segment, size_t length) {
    return length >= 3U && segment[0] == '{' && segment[length - 1U] == '}';
}

static bool segment_is_catchall(const char *segment, size_t length) {
    return length >= 8U && segment[0] == '{' &&
           memchr(segment, ':', length) != NULL &&
           segment[length - 1U] == '}';
}

static size_t route_path_specificity(const char *route_template) {
    const char *cursor;
    size_t specificity = 0U;
    bool in_parameter = false;
    for (cursor = route_template; *cursor != '\0'; ++cursor) {
        if (*cursor == '{') {
            in_parameter = true;
        } else if (*cursor == '}') {
            in_parameter = false;
        } else if (!in_parameter) {
            ++specificity;
        }
    }
    return specificity;
}

static const char *segment_end(const char *cursor) {
    const char *end = strchr(cursor, '/');
    return end == NULL ? cursor + strlen(cursor) : end;
}

bool vr_route_path_matches(const char *route_template, const char *path) {
    const char *route_cursor;
    const char *path_cursor;

    if (route_template == NULL || path == NULL || route_template[0] != '/' || path[0] != '/') {
        return false;
    }

    route_cursor = route_template + 1;
    path_cursor = path + 1;

    for (;;) {
        const char *route_end = segment_end(route_cursor);
        const char *path_end = segment_end(path_cursor);
        const size_t route_length = (size_t)(route_end - route_cursor);
        const size_t path_length = (size_t)(path_end - path_cursor);
        const bool route_done = *route_end == '\0';
        const bool path_done = *path_end == '\0';

        if (route_length == 0U || path_length == 0U) {
            return route_done && path_done && route_length == path_length;
        }

        if (segment_is_catchall(route_cursor, route_length)) {
            return path_length > 0U;
        }

        if (segment_is_parameter(route_cursor, route_length)) {
            if (path_length == 0U) {
                return false;
            }
        } else if (route_length != path_length || memcmp(route_cursor, path_cursor, route_length) != 0) {
            return false;
        }

        if (route_done || path_done) {
            return route_done && path_done;
        }

        route_cursor = route_end + 1;
        path_cursor = path_end + 1;
    }
}

const vr_route_contract *vr_legacy_route_find(const char *method, const char *path) {
    size_t index;
    size_t best_specificity = 0U;
    const vr_route_contract *best = NULL;

    if (method == NULL || path == NULL) {
        return NULL;
    }

    for (index = 0U; index < vr_legacy_route_count; ++index) {
        const vr_route_contract *route = &vr_legacy_routes[index];
        if (strcmp(route->method, method) == 0 && vr_route_path_matches(route->path, path)) {
            const size_t specificity = route_path_specificity(route->path);
            if (best == NULL || specificity > best_specificity) {
                best = route;
                best_specificity = specificity;
            }
        }
    }

    return best;
}

const vr_route_contract *vr_legacy_route_find_in_service(const char *service,
                                                         const char *method,
                                                         const char *path) {
    size_t index;
    size_t best_specificity = 0U;
    const vr_route_contract *best = NULL;
    if (service == NULL || method == NULL || path == NULL) {
        return NULL;
    }
    for (index = 0U; index < vr_legacy_route_count; ++index) {
        const vr_route_contract *route = &vr_legacy_routes[index];
        if (route->service_native_adapter && strcmp(route->service, service) == 0 &&
            strcmp(route->method, method) == 0 &&
            vr_route_path_matches(route->path, path)) {
            const size_t specificity = route_path_specificity(route->path);
            if (best == NULL || specificity > best_specificity) {
                best = route;
                best_specificity = specificity;
            }
        }
    }
    return best;
}
