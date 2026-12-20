#ifndef VIDEOROLL_CONTRACTS_H
#define VIDEOROLL_CONTRACTS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *service;
    const char *method;
    const char *path;
    const char *handler;
    const char *response_model;
    const char *c_migration_status;
    const char *contract_status;
    bool service_native_adapter;
} vr_route_contract;

extern const vr_route_contract vr_legacy_routes[];
extern const size_t vr_legacy_route_count;

bool vr_route_path_matches(const char *route_template, const char *path);
const vr_route_contract *vr_legacy_route_find(const char *method, const char *path);
const vr_route_contract *vr_legacy_route_find_in_service(const char *service,
                                                         const char *method,
                                                         const char *path);

#endif
