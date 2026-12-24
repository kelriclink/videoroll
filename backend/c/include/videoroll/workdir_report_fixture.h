#ifndef VIDEOROLL_WORKDIR_REPORT_FIXTURE_H
#define VIDEOROLL_WORKDIR_REPORT_FIXTURE_H
#include <stddef.h>
#include <stdint.h>

/* Dormant hypothetical post-observation workdir report display only.
 * No real workdir, paths, entries/metadata, selection, checks, eligibility,
 * removal, control, permission, SQL, filesystem, retry or action. */
typedef struct {const char *data;size_t length;} vr_workdir_report_text;
typedef struct {uint64_t scanned_dirs,reclaimable_dirs,total_bytes,reclaimable_bytes;} vr_workdir_report_after;
typedef struct {vr_workdir_report_text marker;uint64_t size_bytes;} vr_workdir_report_observation;
/* At most fifty supplied completed fictional observations; no candidate is
 * considered here. Typed u64 sizes only, wrong-value fallback excluded.
 * deleted_paths field carries inert display markers only, never paths.
 * Output retains four hypothetical after counters and inserts four report
 * outcome fields. No actual work_dir/entries metadata. Caller frees JSON. */
int vr_workdir_report_overlay(const vr_workdir_report_after *after,
    const vr_workdir_report_observation *observations,size_t count,
    const vr_workdir_report_text *errors,size_t error_count,char **json,const char **detail);
#endif
