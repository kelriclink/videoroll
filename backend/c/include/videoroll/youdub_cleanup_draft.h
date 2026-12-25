#ifndef VIDEOROLL_YOUDUB_CLEANUP_DRAFT_H
#define VIDEOROLL_YOUDUB_CLEANUP_DRAFT_H
#include "videoroll/maintenance_cleanup_fixture.h"
#define VR_YOUDUB_CANDIDATES 512U
typedef struct {char task[37],flow[37],job[37],native[37];} vr_youdub_cleanup_candidate;
typedef struct {size_t count;vr_youdub_cleanup_candidate rows[VR_YOUDUB_CANDIDATES];} vr_youdub_cleanup_page;
typedef struct {char relative[5][128];} vr_youdub_cleanup_paths;
typedef struct vr_youdub_cleanup_authority vr_youdub_cleanup_authority;
typedef struct vr_youdub_cleanup_proof vr_youdub_cleanup_proof;
bool vr_youdub_cleanup_paths_draft(const vr_youdub_cleanup_candidate *,vr_youdub_cleanup_paths *);
bool vr_youdub_cleanup_candidates_draft(vr_db_pool *,vr_cleanup_fixture_fs *,const char *,const vr_youdub_cleanup_authority *,
    const atomic_bool *,vr_youdub_cleanup_page *,vr_error *);
bool vr_youdub_cleanup_prove_draft(vr_db_pool *,vr_cleanup_fixture_fs *,vr_db_transaction *,const char *,
    const vr_youdub_cleanup_authority *,const vr_youdub_cleanup_candidate *,vr_youdub_cleanup_proof **,vr_error *);
bool vr_youdub_cleanup_proof_close_draft(vr_youdub_cleanup_proof **,vr_error *);
#endif
