#ifndef VR_STITCH_COUNT_FIXTURE_H
#define VR_STITCH_COUNT_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define VR_STITCH_FIXTURE_MAX 512U
#define VR_STITCH_FIXTURE_TIME_MAX 172800000U
/* Fictional numeric marker and coordinates. No actual words/content or ASR. */
typedef struct {uint32_t start_ms,end_ms;unsigned marker;} vr_stitch_marker;
typedef struct {bool accepted;size_t left_keep,right_skip;} vr_stitch_counts;
/* Normalized equivalence class of a fixed synthetic marker ID only. */
bool vr_stitch_marker_class(unsigned marker,unsigned *class_id);
bool vr_stitch_count_fixture(const vr_stitch_marker *left,size_t left_count,
                             const vr_stitch_marker *right,size_t right_count,
                             uint32_t start_ms,uint32_t overlap_ms,vr_stitch_counts *out);
#endif
