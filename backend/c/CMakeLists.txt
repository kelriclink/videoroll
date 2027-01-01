cmake_minimum_required(VERSION 3.18)

project(videoroll_c VERSION 0.1.0 LANGUAGES C)

enable_testing()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Compile independently buildable feature targets by default. Private variants
# requiring reviewed dependency versions or provisioned endpoints remain opt-in;
# enabling a target here does not install it or change runtime admission policy.
option(VR_WITH_SAU_LOGIN_DRAFT "Build noninstallable synthetic SAU login source draft" ON)
option(VR_WITH_SAU_ACCOUNT_WRITE_DRAFT "Build noninstallable synthetic SAU account source draft" ON)
# SQLite cleanup is only consumed by the generated-root fixture below.
option(VR_WITH_YOUDUB_CLEANUP_SOURCE "Build dormant noninstallable YouDub cleanup source with SQLite" OFF)
option(VR_WITH_MAINTENANCE_CLEANUP_FIXTURE_TEST "Build noninstallable generated-root maintenance cleanup draft" OFF)
option(VR_WITH_SAU_PUBLISH_LIFECYCLE_DRAFT "Build noninstallable synthetic standalone SAU publication draft" ON)
option(VR_WITH_BILI_TYPE_RECOMMEND_DRAFT "Build noninstallable synthetic Bili type recommendation draft" ON)
option(VR_WITH_PUBLISH_ALL_PREPARATION_DRAFT "Build noninstallable publish_all preparation source draft" ON)
option(VR_WITH_SAU_OBSERVED_WORKER_DRAFT "Build noninstallable observed SAU Worker source draft" ON)
option(VR_WITH_SOCIAL_REVIEW_DRAFT "Build noninstallable social publication review source smoke" ON)
option(VR_WITH_EXPLICIT_AFTER_RENDER_PUBLICATION_DRAFT "Build noninstallable automatic after_render upstream source smoke" ON)
option(VR_WITH_BILI_OBSERVED_WORKER_DRAFT "Build noninstallable observed Bili Worker draft" ON)
option(VR_WITH_DYNAMIC_PROFILE_PUBLICATION_DRAFT "Build noninstallable dynamic automatic publication source draft" ON)
option(VR_WITH_BILI_WIRE_DRAFT "Build noninstallable qualified Bili wire controller" ON)
option(VR_WITH_PUBLISH_MEDIA_EVIDENCE_DRAFT "Build noninstallable publication media evidence source draft" ON)
option(VR_WITH_SAU_PROCESS_DRAFT "Build noninstallable qualified SAU process source" ON)
option(VR_WITH_LOCKED_PUBLICATION_RECHECK_DRAFT "Build noninstallable locked publication proof source draft" ON)
option(VR_WITH_BILI_WIRE_BRIDGE_DRAFT "Build noninstallable Bili observed wire bridge" ON)
option(VR_WITH_BILI_SUBTITLE_CONTINUATION_DRAFT "Build noninstallable native subtitle continuation draft" ON)
option(VR_WITH_LOCKED_BILIBILI_DIRECT_DRAFT "Build noninstallable direct Bilibili locked publication source draft" ON)
option(VR_WITH_BILI_SUBTITLE_WIRE_ADAPTER_DRAFT "Build noninstallable Bili subtitle wire adapter" ON)
option(VR_WITH_BILI_COVER_SUBTITLE_BRIDGE_DRAFT "Build noninstallable cover and subtitle Worker continuation source" ON)
option(VR_WITH_H1_BROWSER_READ_DRAFT "Build dormant noninstallable raw H1 read adapter" ON)
# Raw private H1 owners require explicit exact libllhttp versions; fixed-core
# recommendation additionally needs independently provisioned pins/endpoints.
option(VR_WITH_PRIVATE_SAU_DISABLE_H1 "Build noninstallable standalone raw SAU account DELETE" OFF)
option(VR_WITH_PRIVATE_SAU_IMPORT_PROXY "Build noninstalled private orchestrator raw SAU multipart proxy" OFF)
option(VR_WITH_PRIVATE_SAU_DELETE_PROXY "Build noninstalled private orchestrator raw SAU DELETE proxy" OFF)
option(VR_WITH_PRIVATE_WHISPER_DELETE_H1 "Build noninstallable managed Whisper model DELETE" OFF)
option(VR_WITH_H1_OWNED_RECOMMEND_DRAFT "Build noninstallable first-hop recommendation admission source" OFF)
option(VR_WITH_H1_RECOMMEND_FIXED_CORE_DRAFT "Build independently provisioned private fixed-pin recommendation core" OFF)
option(VR_WITH_SAU_H1_IMPORT_PRIVATE "Build non-installed one-attempt native SAU account import listener" OFF)
option(VR_WITH_PRIVATE_EMBEDDING_DELETE_H1 "Build noninstallable supervised embedding model DELETE" OFF)
option(VR_WITH_PRIVATE_WHISPER_DOWNLOAD_H1 "Build noninstallable immutable Whisper snapshot POST" OFF)
option(VR_WITH_SAU_PROCESS_BRIDGE_DRAFT "Build noninstallable SAU observed process bridge" ON)
option(VR_WITH_SAU_LOGIN_PROCESS_DRAFT "Build noninstallable SAU login process source" ON)
option(VR_WITH_SAU_CHECK_PROCESS_DRAFT "Build noninstallable SAU account check process source" ON)
option(VR_WITH_SAU_NATIVE_SCHEDULER_DRAFT "Build noninstallable SAU native scheduler source" ON)
option(VR_WITH_SAU_NATIVE_EXECUTOR_E2E "Run isolated PG18/installed SAU/headed Chromium executor regression (root required)" OFF)
option(VR_WITH_BILI_P2_WORKER_DRAFT "Build noninstallable durable Bilibili P2 Worker source" ON)
option(VR_WITH_BILI_P2_SUBTITLE_REOPEN_DRAFT "Build noninstallable P2 subtitle reopen source" ON)
option(VR_WITH_BILI_P2_RECOVERY_DRAFT "Build noninstallable explicit P2 recovery source" ON)
option(VR_WITH_SAU_RECEIPT_ATTEST_DRAFT "Build noninstallable SAU operator receipt source" ON)
option(VR_WITH_BILI_SUBTITLE_MANUAL_DRAFT "Build noninstallable native subtitle manual/read source" ON)
option(VR_WITH_SAU_CHECK_PROXY "Enable orchestrator SAU recheck behind canonical ingress" ON)
option(VR_WITH_SAU_LOGIN_PROXY "Enable orchestrator login proxy to a qualified local SAU owner" ON)
option(VR_WITH_DESKTOP_PRIVATE_H1 "Build noninstalled fixture-only desktop issue H1 owner" OFF)
option(VR_WITH_BACKEND_LIBRARIES "Link the production backend C libraries" ON)
# Pure fixture/test switches stay opt-in and must not weaken production policy.
option(VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK "Isolated fixture only: enable model catalog loopback mock transport" OFF)
if(VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(FATAL_ERROR "Model catalog loopback fixture is Debug-only and must not be installed")
endif()
option(VR_WITH_EGRESS_FETCH_CONTRACT_TEST "Build offline noninstallable egress fetch contract test" OFF)
option(VR_WITH_REALTIME_CONTRACT_TEST "Build offline noninstallable realtime protocol contract test" OFF)
option(VR_WITH_WHISPER_ZIP_FIXTURE_TEST "Build private synthetic-only Whisper ZIP extraction test" OFF)
option(VR_WITH_CATALOG_PAYLOAD_FIXTURE_TEST "Build standalone synthetic-only catalog payload receipt test" OFF)
option(VR_WITH_TRANSLATION_RECEIPT_FIXTURE_TEST "Build standalone synthetic translation receipt fixture" OFF)

if((VR_WITH_PRIVATE_SAU_DISABLE_H1 OR VR_WITH_PRIVATE_SAU_DELETE_PROXY) AND NOT VR_WITH_BACKEND_LIBRARIES)
    message(FATAL_ERROR "Private SAU DELETE requires backend libraries")
endif()
if(VR_WITH_PRIVATE_WHISPER_DELETE_H1 AND NOT VR_WITH_BACKEND_LIBRARIES)
    message(FATAL_ERROR "Private Whisper DELETE requires backend libraries")
endif()
if(VR_WITH_PRIVATE_EMBEDDING_DELETE_H1 AND NOT VR_WITH_PRIVATE_WHISPER_DELETE_H1)
    message(FATAL_ERROR "Private embedding DELETE requires the reviewed llhttp owner build")
endif()
if(VR_WITH_PRIVATE_WHISPER_DOWNLOAD_H1 AND NOT VR_WITH_PRIVATE_WHISPER_DELETE_H1)
    message(FATAL_ERROR "Private immutable snapshot requires the managed Whisper DELETE owner core")
endif()

if(VR_WITH_H1_OWNED_RECOMMEND_DRAFT AND NOT VR_WITH_BACKEND_LIBRARIES)
    message(FATAL_ERROR "Owned H1 recommendation requires VR_WITH_BACKEND_LIBRARIES")
endif()
if(VR_WITH_H1_RECOMMEND_FIXED_CORE_DRAFT AND NOT VR_WITH_H1_OWNED_RECOMMEND_DRAFT)
    message(FATAL_ERROR "Fixed recommendation variant requires owned H1 source target")
endif()
if((VR_WITH_SAU_H1_IMPORT_PRIVATE OR VR_WITH_PRIVATE_SAU_IMPORT_PROXY) AND NOT VR_WITH_BACKEND_LIBRARIES)
    message(FATAL_ERROR "Private raw SAU import requires backend libraries")
endif()
include(cmake/Dependencies.cmake)

add_library(vr_contracts STATIC
    src/contracts/legacy_routes.c
    src/contracts/path_match.c
)
target_include_directories(vr_contracts PUBLIC include)
target_compile_options(vr_contracts PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
)

add_library(vr_app STATIC
    src/app/config.c
    src/app/error.c
)
target_include_directories(vr_app PUBLIC include)
target_compile_options(vr_app PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
)

add_library(vr_yyjson STATIC third_party/yyjson/src/yyjson.c)
target_include_directories(vr_yyjson PUBLIC third_party/yyjson/src)
target_compile_options(vr_yyjson PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
)

add_library(vr_json STATIC src/infra/json.c)
target_include_directories(vr_json PUBLIC include)
target_link_libraries(vr_json PUBLIC vr_app vr_yyjson)
target_compile_options(vr_json PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
)

if(VR_WITH_BACKEND_LIBRARIES)
    find_package(Threads REQUIRED)
    add_library(vr_storage STATIC src/infra/storage/safe_read.c)
    target_include_directories(vr_storage PUBLIC include)
    target_link_libraries(vr_storage PUBLIC vr_app OpenSSL::Crypto)
    target_compile_options(vr_storage PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    add_library(vr_db STATIC src/infra/db/postgres.c)
    target_include_directories(vr_db PUBLIC include)
    target_link_libraries(vr_db PUBLIC vr_external_deps Threads::Threads)
    target_compile_options(vr_db PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    add_library(vr_crypto STATIC
        src/infra/crypto/openssl.c
        src/infra/crypto/secret_compat.c
    )
    target_include_directories(vr_crypto PUBLIC include)
    target_link_libraries(vr_crypto PUBLIC OpenSSL::Crypto)
    target_compile_options(vr_crypto PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    add_library(vr_auth STATIC src/app/auth.c)
    target_include_directories(vr_auth PUBLIC include)
    target_link_libraries(vr_auth PUBLIC vr_db vr_crypto)
    target_compile_options(vr_auth PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    add_library(vr_services STATIC
        src/services/admin_auth.c
        src/services/alerts.c
        src/services/ai_usage.c
        src/services/management.c
        src/services/workdir_maintenance.c
        src/services/system_resource_runtime.c
        src/services/system_resource_cache.c
        src/services/system_resource_envelope.c
        src/services/system_resource_gpu_projection.c
        src/services/system_resource_probe.c
        src/services/system_resource_kernel_fd.c
        src/services/system_resource_local.c
        src/services/system_resource_local_collect.c
        src/services/system_resource_local_collect_kernel.c
        src/services/system_resource_local_sampler.c
        src/services/system_resource_parallelism.c
        src/services/system_resource_readiness.c
        src/services/system_resource_settings.c
        src/services/workdir_cleanup_lock.c
        src/services/terminal_cleanup_lock.c
        src/services/terminal_cleanup_page.c
        src/services/terminal_cleanup_plan.c
        src/services/terminal_cleanup_fs.c
        src/services/terminal_cleanup_file.c
        src/services/terminal_cleanup_stage.c
        src/services/terminal_youdub.c
        src/services/terminal_youdub_bridge.c
        src/services/terminal_cleanup_run.c
        src/services/terminal_cleanup_scan.c
        src/services/terminal_pending.c
        src/services/terminal_native.c
        src/services/storage_integrity.c
        src/services/storage_retention.c
        src/services/outbox_batch_adopt.c
        src/services/outbox_dispatch_native.c
        src/services/publish_batch_settle.c
        src/services/publish_skip.c
        src/services/dubbing_status.c
        src/services/dubbing_engine_control_draft.c
        src/services/rag_subtitle.c
        src/services/knowledge_native_embedding.c
        src/services/knowledge_original_search.c
        src/services/rag_original_hit_fixture.c
        src/services/rag_lexical_candidates.c
        src/services/rag_context_fixture.c
        src/services/rag_lexical_score.c
        src/services/rag_synthetic_rank.c
        src/services/dubbing_worker.c
        src/services/dubbing_skip.c
        src/services/dubbing_timeline.c
        src/services/dubbing_local.c
        src/services/dubbing_local_finish.c
        src/services/dubbing_bridge.c
        src/services/dubbing_handoff.c
        src/services/dubbing_progress_projection.c
        src/services/index_echo_status.c
        src/services/system_overview_draft.c
        src/services/render_management.c
        src/services/render_profiles.c
        src/services/local_render_policy.c
        src/services/render_recovery.c
        src/services/historical_p2_render.c
        src/services/settings_read.c
        src/services/settings_review.c
        src/services/settings_youtube.c
        src/services/settings_write.c
        src/services/publish_platforms.c
        src/services/bilibili_settings.c
        src/services/bilibili_auth.c
        src/services/bilibili_account_control.c
        src/services/bilibili_browser_bridge.c
        src/services/bilibili_job.c
        src/services/bilibili_read.c
        src/services/bilibili_discovery.c
        src/services/social_accounts.c
        src/services/bilibili_type.c
        src/services/bilibili_recommend_trusted.c
        src/services/bilibili_direct.c
        src/services/bilibili_prepared_meta.c
        src/services/bilibili_prepared_credentials.c
        src/services/bilibili_native_queue.c
        src/services/bilibili_worker_observed_draft.c
        src/services/bilibili_worker_wire_bridge.c
        src/services/bilibili_wire_draft.c
        src/services/bili_subtitle_continuation_draft.c
        src/services/bili_subtitle_wire_adapter_draft.c
        src/services/bili_subtitle_native_queue.c
        src/services/bili_p2_native_queue.c
        src/services/bili_p2_worker_draft.c
        src/services/bili_p2_edit_core.c
        src/services/bilibili_direct_prepare.c
        src/services/bilibili_direct_enqueue.c
        src/services/manual_publish_guard.c
        src/services/publish_prepared_admission.c
        src/services/publish_all_guard.c
        src/services/publish_all_v1.c
        src/services/social_publish_v1.c
        src/services/social_publish_read.c
        src/services/social_publish_reconcile.c
        src/services/sau_direct_admission.c
        src/services/sau_receipt_resolve.c
        src/services/bili_p2_admission.c
        src/services/sau_native_read.c
        src/services/sau_check_admission.c
        src/services/sau_check_worker.c
        src/services/sau_native_runtime.c
        src/services/sau_native_scheduler_draft.c
        src/services/sau_login_process_draft.c
        src/services/sau_check_process_draft.c
        src/services/sau_process_draft.c
        src/services/sau_process_claim_bridge.c
        src/services/sau_publish_lifecycle_draft.c
        src/services/sau_worker_observed_draft.c
        src/services/sau_canonical_policy.c
        src/services/sau_config_policy.c
        src/services/sau_login_service.c
        src/services/sau_login_http.c
        src/services/publish_meta.c
        src/services/publish_draft.c
        src/services/model_provider.c
        src/services/model_client.c
        src/services/model_usage.c
        src/services/model_translation.c
        src/services/translation_batch.c
        src/services/translation_checkpoint.c
        src/services/translation_quality.c
        src/services/translation_glossary.c
        src/services/translation_memory.c
        src/services/translation_prompt.c
        src/services/translate_test.c
        src/services/subtitle_diagnostic_execution.c
        src/services/subtitle_diagnostic_route.c
        src/services/local_embedding_execution.c
        src/services/local_inference_child.c
        src/services/local_native_binding.c
        src/services/translation_fit.c
        src/services/publish_review.c
        src/services/publish_review_model_core.c
        src/services/publish_review_model_runtime.c
        src/services/publish_review_social_draft.c
        src/services/task_publish_reconcile.c
        src/services/outbox_batch_finished.c
        src/services/publish_timeout.c
        src/services/task_read.c
        src/services/task_playout.c
        src/services/task_upload.c
        src/services/task_control.c
        src/services/publish_cancel_reconcile.c
        src/app/vr_workflow_audit.c
        src/services/vr_workflow.c
        src/http/vr_executor.c
        src/services/outbox_audit.c
        src/app/outbox_adopt.c
        src/services/outbox_publish_cleanup.c
        src/services/outbox_publish_dispatch.c
        src/services/task_create.c
    src/services/task_resume_recent.c
        src/services/task_youtube_download.c
        src/services/task_asset_delete.c
        src/services/subtitle_jobs.c
        src/services/subtitle_standalone_admission.c
        src/services/subtitle_model_upload_draft.c
        src/services/model_upload_operator.c
        src/services/model_zip_owned_extract.c
        src/services/model_zip_decoder.c
        src/services/subtitle_dictionary.c
        src/services/dictionary_import_core.c
        src/services/subtitle_knowledge.c
        src/services/subtitle_knowledge_validate.c
        src/services/subtitle_knowledge_import_validate.c
        src/services/subtitle_knowledge_import_rows.c
        src/services/subtitle_knowledge_term.c
        src/services/subtitle_embedding_text.c
        src/services/subtitle_knowledge_execution.c
        src/services/subtitle_providers.c
        src/services/subtitle_remote_models.c
        src/services/catalog_dns.c
        src/services/subtitle_translate_settings.c
        src/services/subtitle_auto_profile.c
        src/services/subtitle_asr_settings.c
        src/services/subtitle_external_whisper.c
        src/services/subtitle_asr_paths.c
        src/services/subtitle_asr_status.c
        src/services/subtitle_asr_runtime.c
        src/services/subtitle_asr_admission.c
        src/services/subtitle_asr_windows.c
        src/services/subtitle_worker_translate.c
        src/services/subtitle_worker_index.c
        src/services/subtitle_worker_memory.c
        src/services/subtitle_translation_plan.c
        src/services/subtitle_translation_checkpoint.c
        src/services/subtitle_translation_trace.c
        src/services/subtitle_caption_selection.c
        src/services/subtitle_worker_captions.c
        src/services/subtitle_external_transcript.c
        src/services/subtitle_external_profile.c
        src/services/subtitle_external_output.c
        src/services/subtitle_external_ledger.c
        src/services/subtitle_external.c
        src/services/subtitle_readability.c
        src/services/subtitle_asr_test.c
        src/services/subtitle_asr_execution.c
        src/services/remote_asr_admission.c
        src/services/subtitle_asr_semantic.c
        src/services/subtitle_asr_timing.c
        src/services/subtitle_asr_overlap.c
        src/services/asr_diagnostic_media.c
        src/services/subtitle_model_proxy_test.c
        src/services/subtitle_model_proxy_execution.c
        src/services/subtitle_knowledge_rebuild_preflight.c
        src/services/subtitle_intel_hardware.c
        src/services/local_inference_devices.c
        src/services/local_asr_plan.c
        src/services/local_asr_controller.c
        src/services/subtitle_queue.c
        src/services/subtitle_embedding_runtime.c
        src/services/subtitle_embedding_test.c
        src/services/subtitle_model_download_test.c
        src/services/subtitle_model_delete.c
        src/services/subtitle_model_store.c
        src/services/snapshot_request_tuple.c
        src/services/subtitle_model_delete_draft.c
        src/services/subtitle_embedding_vector.c
        src/services/subtitle_embedding_literal.c
        src/services/subtitle_embedding_models.c
        src/services/subtitle_agent_skills.c
        src/services/subtitle_browser_gateway.c
        src/services/subtitle_browser_bridge.c
        src/services/subtitle_agents.c
        src/services/subtitle_reports.c
        src/services/subtitle_context_memory.c
        src/services/subtitle_context_delta.c
        src/services/agent_runtime.c
        src/services/agent_runtime_db.c
        src/services/agent_runtime_model.c
        src/services/agent_verification.c
        src/services/desktop_grants_policy.c
        src/services/desktop_grants.c
        src/services/subtitle_request.c
        src/services/subtitle_resume.c
        src/services/subtitle_retranslate.c
        src/services/remote_auto_youtube.c
        src/services/download_recovery.c
        src/services/download_reuse.c
        src/services/download_progress.c
        src/services/native_subtitle_lease.c
        src/services/subtitle_ass_layout.c
        src/services/render_subtitles.c
        src/services/render_profile_resolve.c
        src/services/render_input.c
        src/services/render_dispatch.c
        src/services/render_admission.c
        src/services/render_event_cache.c
        src/services/local_render.c
        src/services/subtitle_srt_codec.c
        src/services/worker_claim.c
        src/services/worker_completion.c
        src/services/worker_failure.c
        src/services/worker_policy.c
        src/services/worker_output_upload.c
        src/services/youtube_meta.c
        src/app/abandoned_upload_gc.c
        src/app/bili_auto_append.c
        src/app/bili_p2_reconcile.c
        src/app/bili_subtitle_reconcile.c
        src/app/render_receipt_worker.c
        src/app/social_handoff.c
        src/app/task_ownership_audit.c
        src/app/worker_group.c
        src/app/youtube_home_worker.c
        src/app/youtube_subscription_worker.c
        src/services/youtube_home_feed.c
        src/services/youtube_home_scan.c
        src/services/youtube_direct_rss_transport.c
        src/services/youtube_sources.c
        src/services/youtube_browser_bridge.c
        src/services/youtube_source_provider_result.c
        src/services/subscription_rss_provider.c
        src/services/youtube_source_process.c
        src/infra/net/trusted_proxy.c
        src/infra/net/curl_runtime.c
    )
    set_property(SOURCE src/services/dubbing_progress_projection.c src/services/render_event_cache.c APPEND PROPERTY COMPILE_OPTIONS
        $<$<C_COMPILER_ID:GNU,Clang>:-ffp-contract=off>)
    set_source_files_properties(src/services/subtitle_agent_skills.c PROPERTIES
        COMPILE_DEFINITIONS "VR_BUILTIN_SKILLS_SOURCE_ROOT=\"${CMAKE_CURRENT_SOURCE_DIR}/../../rust/resources/agent-skills\"")
    target_sources(vr_services PRIVATE src/services/agent_tools.c
        src/services/agent_tools_retrieval.c src/services/agent_provider_cache.c
        src/services/agent_tools_page.c src/services/egress_resolver_stage.c
        src/services/agent_tools_native.c
        src/services/agent_parallel.c src/services/agent_parallel_learning.c
        src/services/agent_gate_fixture.c src/services/agent_terms_fixture.c
        src/services/wiki_response_fixture.c src/services/specialist_action_fixture.c)
    target_sources(vr_services PRIVATE src/services/egress_fetch_lifecycle.c
        src/services/egress_fetch_contract.c src/services/egress_fetch_response.c
        src/services/egress_policy.c)
    target_compile_definitions(vr_services PRIVATE VR_EGRESS_HTTP=1)
    set_property(SOURCE src/services/bilibili_account_control.c
        src/services/bilibili_prepared_credentials.c APPEND PROPERTY COMPILE_DEFINITIONS
        VR_WITH_BILI_NAMED_CHECK=1 VR_WITH_BILI_NAMED_CONTROL=1)
    target_compile_definitions(vr_services PRIVATE VR_BILI_PRODUCTION_WORKER=1)
    target_compile_definitions(vr_services PRIVATE VR_SAU_NATIVE_RUNTIME=1
        VR_ENABLE_QUALIFIED_SAU_NATIVE_SCHEDULER=1
        VR_ENABLE_QUALIFIED_SAU_LOGIN_PROCESS_DRAFT=1
        VR_ENABLE_QUALIFIED_SAU_CHECK_PROCESS_DRAFT=1
        VR_ENABLE_QUALIFIED_SAU_PROCESS_DRAFT=1
        VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE=1
        VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER=1
        VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE=1)
    add_executable(vr_sau_native_authority_test tests/sau_native_authority.c)
    target_compile_definitions(vr_sau_native_authority_test PRIVATE VR_SAU_NATIVE_RUNTIME=1)
    target_compile_options(vr_sau_native_authority_test PRIVATE -UNDEBUG -Wall -Wextra)
    target_link_libraries(vr_sau_native_authority_test PRIVATE vr_services)
    add_test(NAME sau_native_authority COMMAND vr_sau_native_authority_test)
    if(VR_WITH_SAU_NATIVE_EXECUTOR_E2E)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME sau_native_executor_e2e COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/sau_native_executor_e2e.py --binary $<TARGET_FILE:videoroll-c>)
        set_tests_properties(sau_native_executor_e2e PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE LABELS "integration;sau;browser")
    endif()
    target_include_directories(vr_services PUBLIC include)
    if(VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK)
        target_compile_definitions(vr_services PRIVATE VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK=1)
    endif()
    target_link_libraries(vr_services PUBLIC vr_db vr_app vr_auth vr_crypto vr_storage vr_json PkgConfig::ICU_UC PkgConfig::EXPAT m PRIVATE CURL::libcurl vr_libzip OpenSSL::Crypto Threads::Threads)
    target_compile_options(vr_services PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    add_executable(vr_workflow_test tests/vr_workflow_test.c)
    target_link_libraries(vr_workflow_test PRIVATE vr_services)
    target_compile_options(vr_workflow_test PRIVATE -UNDEBUG)
    add_test(NAME vr_workflow_test COMMAND vr_workflow_test)
    option(VR_TEST_WORKFLOW_AUDIT_ISOLATED "Run workflow audit with isolated PostgreSQL and unshare -n" OFF)
    if(VR_TEST_WORKFLOW_AUDIT_ISOLATED)
        add_test(NAME vr_workflow_audit_isolated COMMAND sh -c
            [=[exec unshare -n -- python3 -B "$1" "$(readlink /proc/self/ns/net)" "$2"]=]
            sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/vr_workflow_audit_isolated.py" "$<TARGET_FILE:videoroll-c>")
    endif()
    add_executable(vr_executor_test tests/vr_executor_test.c)
    target_link_libraries(vr_executor_test PRIVATE vr_services Threads::Threads)
    target_compile_options(vr_executor_test PRIVATE -UNDEBUG)
    add_test(NAME vr_executor_test COMMAND vr_executor_test)
    add_executable(vr_agent_tools_test tests/agent_tools_test.c tests/agent_tools_parallel.c)
    target_link_libraries(vr_agent_tools_test PRIVATE vr_services)
    target_compile_options(vr_agent_tools_test PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME agent_tools COMMAND vr_agent_tools_test)
    add_executable(vr_agent_tools_runtime tests/agent_tools_runtime.c)
    target_link_libraries(vr_agent_tools_runtime PRIVATE vr_services Threads::Threads)
    target_compile_options(vr_agent_tools_runtime PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_executable(vr_publish_timeout_fixture EXCLUDE_FROM_ALL tests/publish_timeout_fixture.c)
    target_link_libraries(vr_publish_timeout_fixture PRIVATE vr_services)
    # No production SAU transport is selected. Only the isolated driver supplies one.
    add_executable(vr_social_handoff_fixture EXCLUDE_FROM_ALL tests/social_handoff/driver.c)
    target_link_libraries(vr_social_handoff_fixture PRIVATE vr_services)
    target_compile_options(vr_social_handoff_fixture PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    if(VR_WITH_BILI_OBSERVED_WORKER_DRAFT)
        add_library(vr_bili_observed_worker_draft STATIC EXCLUDE_FROM_ALL src/services/bilibili_worker_observed_draft.c)
        target_link_libraries(vr_bili_observed_worker_draft PRIVATE vr_services)
        target_compile_options(vr_bili_observed_worker_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_BILI_WIRE_DRAFT)
        add_library(vr_bili_wire_draft STATIC EXCLUDE_FROM_ALL src/services/bilibili_wire_draft.c)
        target_link_libraries(vr_bili_wire_draft PRIVATE vr_services vr_external_deps vr_yyjson OpenSSL::Crypto vr_egress_policy)
        target_compile_options(vr_bili_wire_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_SAU_LOGIN_PROCESS_DRAFT)
        add_library(vr_sau_login_process_draft STATIC EXCLUDE_FROM_ALL src/services/sau_login_process_draft.c)
        target_link_libraries(vr_sau_login_process_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_sau_login_process_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_SAU_PROCESS_DRAFT)
        add_library(vr_sau_process_draft STATIC EXCLUDE_FROM_ALL src/services/sau_process_draft.c)
        target_link_libraries(vr_sau_process_draft PRIVATE vr_services vr_yyjson Threads::Threads PkgConfig::ICU_UC)
        target_compile_options(vr_sau_process_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_BILI_WIRE_BRIDGE_DRAFT)
        if(NOT VR_WITH_BILI_WIRE_DRAFT OR NOT VR_WITH_BILI_OBSERVED_WORKER_DRAFT)
            message(FATAL_ERROR "Bili wire bridge source requires both dormant draft libraries")
        endif()
        add_library(vr_bili_wire_bridge_draft STATIC EXCLUDE_FROM_ALL src/services/bilibili_worker_wire_bridge.c)
        target_link_libraries(vr_bili_wire_bridge_draft PRIVATE vr_services vr_bili_wire_draft vr_bili_observed_worker_draft vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_bili_wire_bridge_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_BILI_SUBTITLE_CONTINUATION_DRAFT)
        add_library(vr_bili_subtitle_continuation_draft STATIC EXCLUDE_FROM_ALL src/services/bili_subtitle_continuation_draft.c)
        target_link_libraries(vr_bili_subtitle_continuation_draft PRIVATE vr_services)
        target_compile_options(vr_bili_subtitle_continuation_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_BILI_SUBTITLE_WIRE_ADAPTER_DRAFT)
        if(NOT VR_WITH_BILI_SUBTITLE_CONTINUATION_DRAFT)
            message(FATAL_ERROR "Bili subtitle wire adapter requires dormant continuation source")
        endif()
        add_library(vr_bili_subtitle_wire_adapter_draft STATIC EXCLUDE_FROM_ALL src/services/bili_subtitle_wire_adapter_draft.c)
        target_link_libraries(vr_bili_subtitle_wire_adapter_draft PRIVATE vr_services vr_bili_subtitle_continuation_draft vr_egress_policy vr_external_deps vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_subtitle_wire_adapter_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    if(VR_WITH_BILI_COVER_SUBTITLE_BRIDGE_DRAFT)
        if(NOT VR_WITH_BILI_WIRE_BRIDGE_DRAFT OR NOT VR_WITH_BILI_SUBTITLE_CONTINUATION_DRAFT)
            message(FATAL_ERROR "Bili cover/subtitle bridge requires exact dormant wire and subtitle libraries")
        endif()
        target_link_libraries(vr_bili_observed_worker_draft PRIVATE vr_bili_subtitle_continuation_draft)
        target_link_libraries(vr_bili_wire_bridge_draft PRIVATE vr_bili_subtitle_continuation_draft)
        add_executable(vr_bili_cover_subtitle_bridge_draft EXCLUDE_FROM_ALL tests/bili_cover_subtitle_bridge_draft.c)
        target_link_libraries(vr_bili_cover_subtitle_bridge_draft PRIVATE vr_bili_wire_bridge_draft vr_bili_observed_worker_draft vr_bili_wire_draft vr_bili_subtitle_continuation_draft vr_services)
        target_compile_options(vr_bili_cover_subtitle_bridge_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    add_executable(vr_embedding_root_select_test tests/embedding_root_select_core.c)
    target_link_libraries(vr_embedding_root_select_test PRIVATE vr_services)
    target_compile_options(vr_embedding_root_select_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_path_configuration_test tests/path_configuration.c)
    target_include_directories(vr_path_configuration_test PRIVATE src/services)
    target_link_libraries(vr_path_configuration_test PRIVATE vr_services)
    target_compile_options(vr_path_configuration_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
    add_test(NAME vr_path_configuration_test COMMAND vr_path_configuration_test)
    add_test(NAME vr_deployment_paths_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/deployment_paths.py)
    add_test(NAME vr_rust_retirement_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rust_retirement.py)
    add_executable(vr_auth_config_compat_test tests/auth_config_compat.c)
    target_link_libraries(vr_auth_config_compat_test PRIVATE vr_auth vr_app)
    target_compile_options(vr_auth_config_compat_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-UNDEBUG>)
    add_test(NAME vr_auth_config_compat_test COMMAND vr_auth_config_compat_test)
    add_executable(vr_outbox_batch_finished_test tests/outbox_batch_finished_test.c)
    target_link_libraries(vr_outbox_batch_finished_test PRIVATE vr_services)
    add_test(NAME vr_outbox_batch_finished_test COMMAND vr_outbox_batch_finished_test)
    add_executable(vr_outbox_batch_finished_fixture EXCLUDE_FROM_ALL tests/outbox_batch_finished_driver.c)
    target_link_libraries(vr_outbox_batch_finished_fixture PRIVATE vr_services)
    add_executable(vr_knowledge_import_coordinator_test tests/knowledge_import_coordinator.c tests/knowledge_import_coordinator_test.c)
    target_link_libraries(vr_knowledge_import_coordinator_test PRIVATE vr_services)
    target_compile_options(vr_knowledge_import_coordinator_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_knowledge_import_persist_fixture EXCLUDE_FROM_ALL
        tests/knowledge_import_persist_fixture.c tests/knowledge_import_coordinator.c)
    target_link_libraries(vr_knowledge_import_persist_fixture PRIVATE vr_services)
    target_compile_options(vr_knowledge_import_persist_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_knowledge_import_rows_test tests/knowledge_import_rows_core.c)
    target_link_libraries(vr_knowledge_import_rows_test PRIVATE vr_services)
    target_compile_options(vr_knowledge_import_rows_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_prompt_core_test tests/translation_prompt_core.c)
    target_link_libraries(vr_translation_prompt_core_test PRIVATE vr_services)
    add_executable(vr_translate_test_core_test tests/translate_test_core.c)
    target_link_libraries(vr_translate_test_core_test PRIVATE vr_services)
    add_executable(vr_subtitle_config_regression tests/subtitle_config_regression.c)
    target_include_directories(vr_subtitle_config_regression PRIVATE src/services)
    target_link_libraries(vr_subtitle_config_regression PRIVATE vr_services)
    target_compile_options(vr_subtitle_config_regression PRIVATE -UNDEBUG -Wall -Wextra)
    target_link_options(vr_subtitle_config_regression PRIVATE "LINKER:--wrap=vr_subtitle_translation_chat")
    add_test(NAME vr_subtitle_config_regression COMMAND vr_subtitle_config_regression)
    add_executable(vr_subtitle_import_test tests/subtitle_import.c)
    target_link_libraries(vr_subtitle_import_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_import_test PRIVATE -UNDEBUG -Wall -Wextra)
    add_test(NAME vr_subtitle_import_test COMMAND vr_subtitle_import_test)
    if(VR_WITH_MAINTENANCE_CLEANUP_FIXTURE_TEST)
        add_executable(vr_maintenance_cleanup_fixture EXCLUDE_FROM_ALL
            tests/maintenance_cleanup_fixture.c
            src/services/terminal_cleanup_plan_fixture.c
            src/services/maintenance_cleanup_fs_fixture.c
            src/services/workdir_cleanup_receipt_fixture.c
            src/services/maintenance_request_draft.c)
        target_link_libraries(vr_maintenance_cleanup_fixture PRIVATE vr_services vr_yyjson)
        if(VR_WITH_YOUDUB_CLEANUP_SOURCE)
            find_package(SQLite3 REQUIRED)
            target_sources(vr_maintenance_cleanup_fixture PRIVATE src/services/youdub_cleanup_draft.c)
            target_link_libraries(vr_maintenance_cleanup_fixture PRIVATE SQLite::SQLite3)
        endif()
        target_compile_options(vr_maintenance_cleanup_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-UNDEBUG>)
    endif()
    if(VR_WITH_SAU_PUBLISH_LIFECYCLE_DRAFT)
        add_executable(vr_sau_publish_lifecycle_draft EXCLUDE_FROM_ALL
            tests/sau_publish_lifecycle_draft.c src/services/sau_publish_lifecycle_draft.c)
        target_link_libraries(vr_sau_publish_lifecycle_draft PRIVATE vr_services)
        target_compile_options(vr_sau_publish_lifecycle_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_PUBLISH_ALL_PREPARATION_DRAFT)
        add_executable(vr_publish_all_prepare_draft EXCLUDE_FROM_ALL
            tests/publish_all_prepare_draft.c src/services/publish_all_prepare_draft.c
            src/services/publish_media_evidence_draft.c src/services/publish_media_locked_bridge_draft.c)
        target_link_libraries(vr_publish_all_prepare_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_publish_all_prepare_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_SAU_OBSERVED_WORKER_DRAFT)
        add_library(vr_sau_observed_worker_draft STATIC EXCLUDE_FROM_ALL src/services/sau_worker_observed_draft.c)
        target_include_directories(vr_sau_observed_worker_draft PUBLIC include)
        target_link_libraries(vr_sau_observed_worker_draft PRIVATE vr_services)
        target_compile_options(vr_sau_observed_worker_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_SOCIAL_REVIEW_DRAFT)
        add_executable(vr_social_review_draft EXCLUDE_FROM_ALL tests/publish_review_social_draft.c)
        target_link_libraries(vr_social_review_draft PRIVATE vr_services)
        target_compile_options(vr_social_review_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_DYNAMIC_PROFILE_PUBLICATION_DRAFT)
        add_executable(vr_dynamic_profile_publication_draft EXCLUDE_FROM_ALL
            tests/dynamic_publish_profile_draft.c src/services/dynamic_publish_profile_draft.c
            src/services/publish_all_prepare_draft.c src/services/publish_media_evidence_draft.c src/services/publish_media_locked_bridge_draft.c)
        target_link_libraries(vr_dynamic_profile_publication_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_dynamic_profile_publication_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_PUBLISH_MEDIA_EVIDENCE_DRAFT)
        add_executable(vr_publish_media_evidence_draft EXCLUDE_FROM_ALL
            tests/publish_media_evidence_draft.c src/services/publish_media_evidence_draft.c
            src/services/publish_all_prepare_draft.c src/services/publish_media_locked_bridge_draft.c)
        target_link_libraries(vr_publish_media_evidence_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_publish_media_evidence_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_LOCKED_BILIBILI_DIRECT_DRAFT)
        add_executable(vr_locked_bilibili_direct_draft EXCLUDE_FROM_ALL
            tests/bilibili_direct_locked_draft.c src/services/publish_media_evidence_draft.c
            src/services/publish_media_locked_bridge_draft.c src/services/publish_all_prepare_draft.c)
        target_link_libraries(vr_locked_bilibili_direct_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_locked_bilibili_direct_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_LOCKED_PUBLICATION_RECHECK_DRAFT)
        add_executable(vr_locked_publication_recheck_draft EXCLUDE_FROM_ALL
            tests/publish_locked_recheck_draft.c src/services/publish_all_prepare_draft.c
            src/services/publish_media_evidence_draft.c src/services/publish_media_locked_bridge_draft.c
            src/services/explicit_after_render_publication_draft.c src/services/dynamic_publish_profile_draft.c)
        target_link_libraries(vr_locked_publication_recheck_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_locked_publication_recheck_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_EXPLICIT_AFTER_RENDER_PUBLICATION_DRAFT)
        add_executable(vr_explicit_after_render_publication_draft EXCLUDE_FROM_ALL
            tests/explicit_after_render_publication_draft.c
            src/services/explicit_after_render_publication_draft.c src/services/publish_all_prepare_draft.c
            src/services/publish_media_evidence_draft.c src/services/publish_media_locked_bridge_draft.c)
        target_link_libraries(vr_explicit_after_render_publication_draft PRIVATE vr_services vr_yyjson Threads::Threads)
        target_compile_options(vr_explicit_after_render_publication_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_SAU_RECEIPT_ATTEST_DRAFT)
        add_library(vr_sau_receipt_attest_draft STATIC EXCLUDE_FROM_ALL src/services/sau_receipt_attest_draft.c)
        target_link_libraries(vr_sau_receipt_attest_draft PRIVATE vr_services vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_sau_receipt_attest_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_SAU_PROCESS_BRIDGE_DRAFT)
        if(NOT VR_WITH_SAU_PROCESS_DRAFT OR NOT VR_WITH_SAU_OBSERVED_WORKER_DRAFT)
            message(FATAL_ERROR "SAU bridge requires both dormant process and observed sources")
        endif()
        add_library(vr_sau_private_canonical_draft STATIC EXCLUDE_FROM_ALL src/services/sau_canonical_policy.c)
        target_link_libraries(vr_sau_private_canonical_draft PRIVATE vr_services vr_yyjson)
        target_compile_options(vr_sau_private_canonical_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
        target_link_libraries(vr_sau_process_draft PRIVATE vr_sau_private_canonical_draft vr_sau_observed_worker_draft)
        add_library(vr_sau_process_bridge_draft STATIC EXCLUDE_FROM_ALL src/services/sau_process_claim_bridge.c src/services/sau_publish_lifecycle_draft.c)
        target_link_libraries(vr_sau_process_bridge_draft PRIVATE vr_services vr_sau_process_draft vr_sau_observed_worker_draft vr_sau_private_canonical_draft vr_yyjson)
        target_compile_options(vr_sau_process_bridge_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_SAU_CHECK_PROCESS_DRAFT)
        if(NOT VR_WITH_SAU_PROCESS_BRIDGE_DRAFT)
            message(FATAL_ERROR "SAU check process requires dormant private canonical source")
        endif()
        add_library(vr_sau_check_process_draft STATIC EXCLUDE_FROM_ALL src/services/sau_check_process_draft.c)
        target_link_libraries(vr_sau_check_process_draft PRIVATE vr_services vr_sau_private_canonical_draft Threads::Threads)
        target_compile_options(vr_sau_check_process_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_SAU_NATIVE_SCHEDULER_DRAFT)
        if(NOT TARGET vr_sau_login_process_draft OR NOT TARGET vr_sau_check_process_draft OR NOT TARGET vr_sau_process_bridge_draft)
            message(FATAL_ERROR "SAU native scheduler requires independently integrated login, check and publish process drafts")
        endif()
        add_library(vr_sau_native_scheduler_draft STATIC EXCLUDE_FROM_ALL src/services/sau_native_scheduler_draft.c)
        target_link_libraries(vr_sau_native_scheduler_draft PRIVATE vr_services vr_sau_login_process_draft vr_sau_check_process_draft vr_sau_process_bridge_draft)
        target_compile_options(vr_sau_native_scheduler_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_BILI_P2_RECOVERY_DRAFT)
        add_library(vr_bili_p2_recovery_draft STATIC EXCLUDE_FROM_ALL src/services/bili_p2_recovery_draft.c)
        target_link_libraries(vr_bili_p2_recovery_draft PRIVATE vr_services vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_p2_recovery_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_BILI_SUBTITLE_MANUAL_DRAFT)
        add_library(vr_bili_subtitle_manual_draft STATIC EXCLUDE_FROM_ALL src/services/bili_subtitle_manual_draft.c)
        target_link_libraries(vr_bili_subtitle_manual_draft PRIVATE vr_services vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_subtitle_manual_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_BILI_P2_SUBTITLE_REOPEN_DRAFT)
        add_library(vr_bili_p2_subtitle_reopen_draft STATIC EXCLUDE_FROM_ALL src/services/bili_p2_subtitle_reopen_draft.c)
        target_link_libraries(vr_bili_p2_subtitle_reopen_draft PRIVATE vr_services)
        target_compile_options(vr_bili_p2_subtitle_reopen_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(VR_WITH_BILI_P2_WORKER_DRAFT)
        add_library(vr_bili_p2_worker_draft STATIC EXCLUDE_FROM_ALL src/services/bili_p2_worker_draft.c)
        target_link_libraries(vr_bili_p2_worker_draft PRIVATE vr_services vr_yyjson m)
        target_compile_options(vr_bili_p2_worker_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    add_executable(vr_terminal_native_core_test tests/terminal_native_core.c)
    target_link_libraries(vr_terminal_native_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_native_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_pending_core_test tests/terminal_pending_core.c)
    target_link_libraries(vr_terminal_pending_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_pending_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_workdir_candidate_core_test tests/workdir_candidate_core.c)
    target_link_libraries(vr_workdir_candidate_core_test PRIVATE vr_services)
    target_compile_options(vr_workdir_candidate_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_youdub_bridge_core_test EXCLUDE_FROM_ALL tests/terminal_youdub_bridge_core.c)
    target_link_libraries(vr_terminal_youdub_bridge_core_test PRIVATE vr_services Threads::Threads)
    target_compile_options(vr_terminal_youdub_bridge_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_youdub_run_core_test EXCLUDE_FROM_ALL tests/terminal_youdub_run_core.c)
    target_link_libraries(vr_terminal_youdub_run_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_youdub_run_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    foreach(symbol vr_terminal_cleanup_acquire vr_terminal_cleanup_renew vr_terminal_cleanup_release
            vr_terminal_cleanup_page_read vr_terminal_youdub_candidates vr_terminal_youdub_lock
            vr_db_query_params vr_db_transaction_query vr_db_result_free vr_db_result_affected_rows
            vr_db_transaction_commit vr_db_transaction_rollback_checked vr_db_transaction_rollback)
        target_link_options(vr_terminal_youdub_run_core_test PRIVATE "LINKER:--wrap=${symbol}")
    endforeach()
    add_executable(vr_terminal_youdub_proof_core_test EXCLUDE_FROM_ALL tests/terminal_youdub_proof_core.c)
    target_link_libraries(vr_terminal_youdub_proof_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_youdub_proof_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_stage_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_stage_core.c)
    target_link_libraries(vr_terminal_cleanup_stage_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_stage_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_pin_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_pin_core.c)
    target_link_libraries(vr_terminal_cleanup_pin_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_pin_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_run_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_run_core.c)
    target_link_libraries(vr_terminal_cleanup_run_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_run_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_pending_record_core_test EXCLUDE_FROM_ALL tests/terminal_pending_record_core.c)
    target_link_libraries(vr_terminal_pending_record_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_pending_record_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_file_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_file_core.c)
    target_link_libraries(vr_terminal_cleanup_file_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_file_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_fs_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_fs_core.c)
    target_link_libraries(vr_terminal_cleanup_fs_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_fs_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_plan_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_plan_core.c)
    target_link_libraries(vr_terminal_cleanup_plan_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_plan_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_page_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_page_core.c)
    target_link_libraries(vr_terminal_cleanup_page_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_page_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_terminal_cleanup_lock_core_test EXCLUDE_FROM_ALL tests/terminal_cleanup_lock_core.c)
    target_link_libraries(vr_terminal_cleanup_lock_core_test PRIVATE vr_services)
    target_compile_options(vr_terminal_cleanup_lock_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_workdir_cleanup_lock_core_test tests/workdir_cleanup_lock_core.c)
    target_link_libraries(vr_workdir_cleanup_lock_core_test PRIVATE vr_services)
    target_compile_options(vr_workdir_cleanup_lock_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    target_compile_options(vr_translate_test_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    target_compile_options(vr_translation_prompt_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_pipeline_fixture_test tests/translation_pipeline_fixture.c)
    target_link_libraries(vr_translation_pipeline_fixture_test PRIVATE vr_services)
    target_compile_options(vr_translation_pipeline_fixture_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_memory_core_test tests/translation_memory_core.c)
    target_link_libraries(vr_translation_memory_core_test PRIVATE vr_services)
    target_compile_options(vr_translation_memory_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_glossary_core_test tests/translation_glossary_core.c)
    target_link_libraries(vr_translation_glossary_core_test PRIVATE vr_services)
    target_compile_options(vr_translation_glossary_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_quality_core_test tests/translation_quality_core.c)
    target_link_libraries(vr_translation_quality_core_test PRIVATE vr_services)
    target_compile_options(vr_translation_quality_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_translation_checkpoint_core_test tests/translation_checkpoint_core.c)
    target_link_libraries(vr_translation_checkpoint_core_test PRIVATE vr_services)
    target_compile_options(vr_translation_checkpoint_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(videoroll-c-inference src/inference/main.c src/inference/silero.c src/inference/whisper.c)
    target_link_libraries(videoroll-c-inference PRIVATE vr_yyjson PkgConfig::ICU_UC m ${CMAKE_DL_LIBS})
    target_compile_options(videoroll-c-inference PRIVATE -Wall -Wextra -Wshadow -Wstrict-prototypes)
    foreach(script IN ITEMS cuda_asr.py gpu_cooperative.py)
        configure_file(../../scripts/native/${script} scripts/native/${script} COPYONLY)
    endforeach()
    add_dependencies(vr_services videoroll-c-inference)
    add_executable(vr_subtitle_translation_trace_test EXCLUDE_FROM_ALL tests/subtitle_translation_trace.c)
    target_include_directories(vr_subtitle_translation_trace_test PRIVATE src/services)
    target_link_libraries(vr_subtitle_translation_trace_test PRIVATE vr_services vr_crypto)
    target_compile_options(vr_subtitle_translation_trace_test PRIVATE -UNDEBUG -Wall -Wextra)
    target_link_options(vr_subtitle_translation_trace_test PRIVATE
        "LINKER:--wrap=vr_subtitle_check" "LINKER:--wrap=vr_subtitle_guard")
    add_executable(vr_subtitle_asr_worker_test EXCLUDE_FROM_ALL tests/subtitle_asr_worker.c)
    target_include_directories(vr_subtitle_asr_worker_test PRIVATE src/services)
    target_link_libraries(vr_subtitle_asr_worker_test PRIVATE vr_services vr_crypto)
    target_compile_options(vr_subtitle_asr_worker_test PRIVATE -UNDEBUG -Wall -Wextra)
    foreach(symbol IN ITEMS vr_subtitle_check vr_subtitle_guard vr_subtitle_save_checkpoint
            vr_subtitle_log_window vr_external_whisper_request vr_asr_infer vr_youtube_caption_fetch
            vr_subtitle_record_assignment vr_subtitle_report_progress vr_settings_youtube_runtime_input_json
            vr_subtitle_chat_request vr_subtitle_memory_recall vr_subtitle_remember vr_subtitle_rag_snapshot)
        target_link_options(vr_subtitle_asr_worker_test PRIVATE "LINKER:--wrap=${symbol}")
    endforeach()

    add_executable(vr_translation_batch_core_test tests/translation_batch_core.c)
    target_link_libraries(vr_translation_batch_core_test PRIVATE vr_services)
    target_compile_options(vr_translation_batch_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_model_translation_core_test tests/model_translation_core.c)
    target_link_libraries(vr_model_translation_core_test PRIVATE vr_services)
    target_compile_options(vr_model_translation_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_bili_recommend_owned_preflight EXCLUDE_FROM_ALL tests/bili_recommend_owned_preflight.c)
    target_link_libraries(vr_bili_recommend_owned_preflight PRIVATE vr_services)
    target_compile_options(vr_bili_recommend_owned_preflight PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_executable(vr_bili_recommend_owned_db_driver EXCLUDE_FROM_ALL tests/bili_recommend_owned_db_driver.c)
    target_link_libraries(vr_bili_recommend_owned_db_driver PRIVATE vr_services)
    target_compile_options(vr_bili_recommend_owned_db_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    add_executable(vr_model_usage_core_test tests/model_usage_core.c)
    target_link_libraries(vr_model_usage_core_test PRIVATE vr_services)
    target_compile_options(vr_model_usage_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_model_client_core_test tests/model_client_core.c)
    target_link_libraries(vr_model_client_core_test PRIVATE vr_services)
    target_compile_options(vr_model_client_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_model_provider_core_test tests/model_provider_core.c)
    target_link_libraries(vr_model_provider_core_test PRIVATE vr_services)
    target_compile_options(vr_model_provider_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_bilibili_direct_core_test tests/bilibili_direct_core.c)
    target_link_libraries(vr_bilibili_direct_core_test PRIVATE vr_services)
    target_compile_options(vr_bilibili_direct_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    if(VR_WITH_BILI_TYPE_RECOMMEND_DRAFT)
        add_executable(vr_bili_type_recommend_draft EXCLUDE_FROM_ALL
            tests/bilibili_type_recommend_draft.c src/services/bilibili_type_recommend_draft.c)
        target_link_libraries(vr_bili_type_recommend_draft PRIVATE vr_services vr_yyjson vr_external_deps)
        target_compile_options(vr_bili_type_recommend_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    add_executable(vr_bilibili_type_core_test tests/bilibili_type_core.c)
    target_link_libraries(vr_bilibili_type_core_test PRIVATE vr_services)
    target_compile_options(vr_bilibili_type_core_test PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Pure policy shared by the dormant egress drafts and private subscription RSS.
    add_library(vr_egress_policy STATIC src/services/egress_policy.c src/services/egress_resolver_stage.c)
    target_include_directories(vr_egress_policy PUBLIC include)
    target_link_libraries(vr_egress_policy PRIVATE vr_yyjson vr_external_deps Threads::Threads m)
    target_link_libraries(vr_services PRIVATE vr_egress_policy)
    target_compile_options(vr_egress_policy PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_egress_policy_test tests/egress_policy.c)
    add_test(NAME vr_egress_policy_test COMMAND vr_egress_policy_test)
    target_link_libraries(vr_egress_policy_test PRIVATE vr_egress_policy)
    target_compile_options(vr_egress_policy_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_egress_resolver_stage_test tests/egress_resolver_stage.c)
    target_link_libraries(vr_egress_resolver_stage_test PRIVATE vr_egress_policy)
    target_compile_options(vr_egress_resolver_stage_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_db_prepared_cache_test tests/db_prepared_cache.c)
    target_link_libraries(vr_db_prepared_cache_test PRIVATE vr_db vr_app)
    target_compile_options(vr_db_prepared_cache_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-UNDEBUG>)
    add_executable(vr_db_commit_checked_test tests/db_commit_checked.c)
    target_link_libraries(vr_db_commit_checked_test PRIVATE vr_db vr_app)
    target_compile_options(vr_db_commit_checked_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-UNDEBUG>)
    add_executable(vr_db_commit_test tests/db_commit.c)
    target_link_libraries(vr_db_commit_test PRIVATE vr_db vr_app)
    target_compile_options(vr_db_commit_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_dictionary_import_core_test tests/dictionary_import_core.c)
    target_link_libraries(vr_dictionary_import_core_test PRIVATE vr_services)
    target_compile_options(vr_dictionary_import_core_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_knowledge_term_fixture EXCLUDE_FROM_ALL tests/subtitle_knowledge_term_fixture.c)
    target_link_libraries(vr_knowledge_term_fixture PRIVATE vr_services)
    target_compile_options(vr_knowledge_term_fixture PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_dictionary_promote_transaction_fixture EXCLUDE_FROM_ALL tests/dictionary_promote_transaction.c)
    target_link_libraries(vr_dictionary_promote_transaction_fixture PRIVATE vr_services)
    target_compile_options(vr_dictionary_promote_transaction_fixture PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_dictionary_import_stream_http_fixture EXCLUDE_FROM_ALL tests/dictionary_import_stream_http_fixture.c)
    target_link_libraries(vr_dictionary_import_stream_http_fixture PRIVATE vr_services vr_external_deps)
    target_compile_options(vr_dictionary_import_stream_http_fixture PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_storage_new_file_test tests/storage_new_file.c)
    target_link_libraries(vr_storage_new_file_test PRIVATE vr_storage vr_app vr_crypto Threads::Threads)
    target_compile_options(vr_storage_new_file_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_subtitle_context_delta_test tests/subtitle_context_delta.c)
    target_link_libraries(vr_subtitle_context_delta_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_context_delta_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_subtitle_embedding_literal_test tests/subtitle_embedding_literal.c)
    target_link_libraries(vr_subtitle_embedding_literal_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_embedding_literal_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_wiki_response_driver EXCLUDE_FROM_ALL
        tests/wiki_response_driver.c src/services/wiki_response_fixture.c)
    target_link_libraries(vr_wiki_response_driver PRIVATE vr_services)
    target_compile_options(vr_wiki_response_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_specialist_action_driver EXCLUDE_FROM_ALL
        tests/specialist_action_driver.c src/services/specialist_action_fixture.c)
    target_link_libraries(vr_specialist_action_driver PRIVATE vr_services)
    target_compile_options(vr_specialist_action_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_agent_gate_driver EXCLUDE_FROM_ALL
        tests/agent_gate_driver.c src/services/agent_gate_fixture.c)
    target_link_libraries(vr_agent_gate_driver PRIVATE vr_services)
    target_compile_options(vr_agent_gate_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_agent_serial_virtual_driver EXCLUDE_FROM_ALL
        tests/agent_serial_virtual_driver.c src/services/agent_serial_virtual_fixture.c)
    target_include_directories(vr_agent_serial_virtual_driver PRIVATE include)
    target_link_libraries(vr_agent_serial_virtual_driver PRIVATE vr_yyjson)
    target_compile_options(vr_agent_serial_virtual_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_agent_evidence_projection_driver EXCLUDE_FROM_ALL
        tests/agent_evidence_projection_driver.c src/services/agent_evidence_projection_fixture.c)
    target_include_directories(vr_agent_evidence_projection_driver PRIVATE include)
    target_link_libraries(vr_agent_evidence_projection_driver PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_agent_evidence_projection_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_agent_context_finish_driver EXCLUDE_FROM_ALL
        tests/agent_context_finish_driver.c src/services/agent_context_finish_fixture.c
        src/services/agent_terms_fixture.c)
    target_link_libraries(vr_agent_context_finish_driver PRIVATE vr_services vr_crypto)
    target_compile_options(vr_agent_context_finish_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_agent_terms_driver EXCLUDE_FROM_ALL
        tests/agent_terms_driver.c src/services/agent_terms_fixture.c)
    target_link_libraries(vr_agent_terms_driver PRIVATE vr_services)
    target_compile_options(vr_agent_terms_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    add_executable(vr_rag_context_driver EXCLUDE_FROM_ALL
        tests/rag_context_driver.c src/services/rag_context_fixture.c)
    target_link_libraries(vr_rag_context_driver PRIVATE vr_services vr_crypto)
    target_compile_options(vr_rag_context_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Dormant fictional scalar-count/weight/fallback diagnostics only.
    add_executable(vr_segment_count_fixture EXCLUDE_FROM_ALL
        tests/segment_count_fixture.c src/services/segment_count_fixture.c)
    target_include_directories(vr_segment_count_fixture PRIVATE include)
    target_link_libraries(vr_segment_count_fixture PRIVATE vr_yyjson m)
    target_compile_options(vr_segment_count_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    # Dormant fictional numeric stitch retained-count diagnostics only.
    add_executable(vr_stitch_count_fixture EXCLUDE_FROM_ALL
        tests/stitch_count_fixture.c src/services/stitch_count_fixture.c)
    target_include_directories(vr_stitch_count_fixture PRIVATE include)
    target_link_libraries(vr_stitch_count_fixture PRIVATE vr_yyjson m)
    target_compile_options(vr_stitch_count_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    # Dormant fictional ASR geometry and equality diagnostics only.
    add_executable(vr_asr_geometry_fixture EXCLUDE_FROM_ALL
        tests/asr_geometry_fixture.c src/services/asr_geometry_fixture.c)
    target_include_directories(vr_asr_geometry_fixture PRIVATE include)
    target_link_libraries(vr_asr_geometry_fixture PRIVATE vr_yyjson m)
    target_compile_options(vr_asr_geometry_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    # Dormant typed fictional marker counters; no real text or telemetry linkage.
    add_executable(vr_trace_counter_fixture EXCLUDE_FROM_ALL
        tests/trace_counter_fixture.c src/services/trace_counter_fixture.c)
    target_include_directories(vr_trace_counter_fixture PRIVATE include)
    target_link_libraries(vr_trace_counter_fixture PRIVATE vr_yyjson)
    target_compile_options(vr_trace_counter_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    # Dormant pure synthetic Index result / virtual event ledger only.
    add_executable(vr_index_event_fixture EXCLUDE_FROM_ALL
        tests/index_event_fixture.c src/services/index_event_fixture.c)
    target_include_directories(vr_index_event_fixture PRIVATE include)
    target_link_libraries(vr_index_event_fixture PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_index_event_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_rag_original_hit_driver EXCLUDE_FROM_ALL
        tests/rag_original_hit_driver.c src/services/rag_original_hit_fixture.c)
    target_include_directories(vr_rag_original_hit_driver PRIVATE include)
    target_link_libraries(vr_rag_original_hit_driver PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_rag_original_hit_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_rag_synthetic_rank_fixture EXCLUDE_FROM_ALL
        tests/rag_synthetic_rank_fixture.c src/services/rag_synthetic_rank.c)
    target_include_directories(vr_rag_synthetic_rank_fixture PRIVATE include)
    target_link_libraries(vr_rag_synthetic_rank_fixture PRIVATE vr_yyjson m)
    target_compile_options(vr_rag_synthetic_rank_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_rag_lexical_score_fixture EXCLUDE_FROM_ALL
        tests/rag_lexical_score_fixture.c src/services/rag_lexical_score.c)
    target_include_directories(vr_rag_lexical_score_fixture PRIVATE include)
    target_link_libraries(vr_rag_lexical_score_fixture PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_rag_lexical_score_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_rag_lexical_candidates_fixture EXCLUDE_FROM_ALL
        tests/rag_lexical_candidates_fixture.c src/services/rag_lexical_candidates.c)
    target_include_directories(vr_rag_lexical_candidates_fixture PRIVATE include)
    target_link_libraries(vr_rag_lexical_candidates_fixture PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_rag_lexical_candidates_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_subtitle_embedding_text_fixture EXCLUDE_FROM_ALL
        tests/subtitle_embedding_text_fixture.c)
    target_link_libraries(vr_subtitle_embedding_text_fixture PRIVATE vr_services vr_crypto)
    target_compile_options(vr_subtitle_embedding_text_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Synthetic knowledge-create vector bind tuple only, no SQL/model.
    add_executable(vr_knowledge_write_row_driver EXCLUDE_FROM_ALL
        tests/knowledge_write_row_driver.c src/services/knowledge_write_row_fixture.c
        src/services/rag_original_hit_fixture.c)
    target_include_directories(vr_knowledge_write_row_driver PRIVATE include)
    target_link_libraries(vr_knowledge_write_row_driver PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_knowledge_write_row_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_knowledge_vector_bind_test EXCLUDE_FROM_ALL
        tests/knowledge_vector_bind.c src/services/knowledge_vector_bind.c)
    target_link_libraries(vr_knowledge_vector_bind_test PRIVATE vr_services vr_crypto)
    target_compile_options(vr_knowledge_vector_bind_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Synthetic vector-aware dictionary promotion internal row only.
    add_executable(vr_dictionary_vector_row_test EXCLUDE_FROM_ALL
        tests/dictionary_vector_row.c src/services/dictionary_vector_row.c
        src/services/knowledge_vector_bind.c)
    target_link_libraries(vr_dictionary_vector_row_test PRIVATE vr_services vr_crypto)
    target_compile_options(vr_dictionary_vector_row_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Synthetic virtual knowledge rebuild batch loop only, no SQL/model.
    add_executable(vr_rebuild_virtual_batch_test EXCLUDE_FROM_ALL
        tests/rebuild_virtual_batch.c src/services/rebuild_virtual_batch.c)
    target_link_libraries(vr_rebuild_virtual_batch_test PRIVATE vr_services vr_crypto)
    target_compile_options(vr_rebuild_virtual_batch_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    add_executable(vr_subtitle_embedding_vector_test tests/subtitle_embedding_vector.c)
    target_link_libraries(vr_subtitle_embedding_vector_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_embedding_vector_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    if(VR_WITH_DESKTOP_PRIVATE_H1)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            message(FATAL_ERROR "Private desktop owner requires Linux Unix peer credentials")
        endif()
        set(VR_DESKTOP_H1_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp version")
        if(NOT VR_DESKTOP_H1_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Set VR_DESKTOP_H1_LLHTTP_VERSION to the reviewed exact libllhttp version")
        endif()
        pkg_check_modules(LLHTTP_DESKTOP REQUIRED IMPORTED_TARGET "libllhttp=${VR_DESKTOP_H1_LLHTTP_VERSION}")
        add_executable(vr_desktop_grants_private_h1 EXCLUDE_FROM_ALL src/services/desktop_grants_private_h1.c)
        target_link_libraries(vr_desktop_grants_private_h1 PRIVATE vr_services PkgConfig::LLHTTP_DESKTOP)
        target_compile_options(vr_desktop_grants_private_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    add_executable(vr_desktop_grants_policy_driver tests/desktop_grants_policy_driver.c)
    target_link_libraries(vr_desktop_grants_policy_driver PRIVATE vr_services)
    target_compile_options(vr_desktop_grants_policy_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Isolated transaction prototype; not linked into server or installed.
    add_executable(vr_desktop_grants_transaction_driver tests/desktop_grants_transaction_driver.c)
    target_link_libraries(vr_desktop_grants_transaction_driver PRIVATE vr_services)
    target_compile_options(vr_desktop_grants_transaction_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Dormant service adapter only; no listener or installation.
    add_executable(vr_desktop_grants_service_driver EXCLUDE_FROM_ALL tests/desktop_grants_service_driver.c)
    target_link_libraries(vr_desktop_grants_service_driver PRIVATE vr_services)
    target_compile_options(vr_desktop_grants_service_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        # Dormant synthetic native subtitle track selection and CID projection.
        add_library(vr_bili_subtitle_plan_core STATIC EXCLUDE_FROM_ALL src/services/bili_subtitle_plan_core.c)
        target_include_directories(vr_bili_subtitle_plan_core PUBLIC include)
        target_link_libraries(vr_bili_subtitle_plan_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_subtitle_plan_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_subtitle_plan_fixture EXCLUDE_FROM_ALL tests/bili_subtitle_plan_fixture.c)
        target_link_libraries(vr_bili_subtitle_plan_fixture PRIVATE vr_bili_subtitle_plan_core)
        target_compile_options(vr_bili_subtitle_plan_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic native subtitle receipt diagnostics, lexical marker and backoff.
        add_library(vr_bili_subtitle_receipt_plan STATIC EXCLUDE_FROM_ALL src/services/bili_subtitle_receipt_plan.c)
        target_include_directories(vr_bili_subtitle_receipt_plan PUBLIC include)
        target_link_libraries(vr_bili_subtitle_receipt_plan PUBLIC vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_subtitle_receipt_plan PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_subtitle_receipt_plan_fixture EXCLUDE_FROM_ALL tests/bili_subtitle_receipt_plan_fixture.c)
        target_link_libraries(vr_bili_subtitle_receipt_plan_fixture PRIVATE vr_bili_subtitle_receipt_plan)
        target_compile_options(vr_bili_subtitle_receipt_plan_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic P2 read identity/reconciliation predicates only.
        add_library(vr_bili_p2_identity_core STATIC EXCLUDE_FROM_ALL src/services/bili_p2_identity_core.c)
        target_include_directories(vr_bili_p2_identity_core PUBLIC include)
        target_link_libraries(vr_bili_p2_identity_core PUBLIC vr_json vr_yyjson)
        target_compile_options(vr_bili_p2_identity_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_p2_identity_fixture EXCLUDE_FROM_ALL tests/bili_p2_identity_fixture.c)
        target_link_libraries(vr_bili_p2_identity_fixture PRIVATE vr_bili_p2_identity_core)
        target_compile_options(vr_bili_p2_identity_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic decoded collection title/assigned/page mapping.
        add_library(vr_bili_collection_core STATIC EXCLUDE_FROM_ALL src/services/bili_collection_core.c)
        target_include_directories(vr_bili_collection_core PUBLIC include)
        target_link_libraries(vr_bili_collection_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_collection_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_collection_fixture EXCLUDE_FROM_ALL tests/bili_collection_fixture.c)
        target_link_libraries(vr_bili_collection_fixture PRIVATE vr_bili_collection_core)
        target_compile_options(vr_bili_collection_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic collection public-state and virtual observed/defer diagnostics.
        add_library(vr_bili_collection_state_fixture_core STATIC EXCLUDE_FROM_ALL src/services/bili_collection_state_fixture.c)
        target_include_directories(vr_bili_collection_state_fixture_core PUBLIC include)
        target_link_libraries(vr_bili_collection_state_fixture_core PUBLIC vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_collection_state_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_collection_state_fixture EXCLUDE_FROM_ALL tests/bili_collection_state_fixture.c)
        target_link_libraries(vr_bili_collection_state_fixture PRIVATE vr_bili_collection_state_fixture_core)
        target_compile_options(vr_bili_collection_state_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant numeric-only UPOS multipart arithmetic and synthetic completion order.
        add_library(vr_bili_upos_core STATIC EXCLUDE_FROM_ALL src/services/bili_upos_core.c)
        target_include_directories(vr_bili_upos_core PUBLIC include)
        target_compile_options(vr_bili_upos_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_upos_fixture EXCLUDE_FROM_ALL tests/bili_upos_fixture.c)
        target_link_libraries(vr_bili_upos_fixture PRIVATE vr_bili_upos_core vr_yyjson)
        target_compile_options(vr_bili_upos_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic first-archive metadata/body only.
        add_library(vr_bili_archive_core STATIC EXCLUDE_FROM_ALL src/services/bili_archive_core.c)
        target_include_directories(vr_bili_archive_core PUBLIC include)
        target_link_libraries(vr_bili_archive_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_archive_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_archive_fixture EXCLUDE_FROM_ALL tests/bili_archive_fixture.c)
        target_link_libraries(vr_bili_archive_fixture PRIVATE vr_bili_archive_core)
        target_compile_options(vr_bili_archive_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic response classification/description proposal only.
        add_library(vr_bili_receipt_core STATIC EXCLUDE_FROM_ALL src/services/bili_receipt_core.c)
        target_include_directories(vr_bili_receipt_core PUBLIC include)
        target_link_libraries(vr_bili_receipt_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_receipt_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_receipt_fixture EXCLUDE_FROM_ALL tests/bili_receipt_fixture.c)
        target_link_libraries(vr_bili_receipt_fixture PRIVATE vr_bili_receipt_core)
        target_compile_options(vr_bili_receipt_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic P2 edit body only, no live account/media/transport.
        add_library(vr_bili_p2_edit_core STATIC EXCLUDE_FROM_ALL src/services/bili_p2_edit_core.c)
        target_include_directories(vr_bili_p2_edit_core PUBLIC include)
        target_link_libraries(vr_bili_p2_edit_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_p2_edit_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_p2_edit_fixture EXCLUDE_FROM_ALL tests/bili_p2_edit_fixture.c)
        target_link_libraries(vr_bili_p2_edit_fixture PRIVATE vr_bili_p2_edit_core)
        target_compile_options(vr_bili_p2_edit_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic creator-row verification/mapping, no live publication.
        add_library(vr_bili_activity_core STATIC EXCLUDE_FROM_ALL src/services/bili_activity_core.c)
        target_include_directories(vr_bili_activity_core PUBLIC include)
        target_link_libraries(vr_bili_activity_core PUBLIC vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_bili_activity_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_activity_fixture EXCLUDE_FROM_ALL tests/bili_activity_fixture.c)
        target_link_libraries(vr_bili_activity_fixture PRIVATE vr_bili_activity_core)
        target_compile_options(vr_bili_activity_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic public activity display/relevance/discovery text diagnostics.
        add_library(vr_bili_activity_display_fixture_core STATIC EXCLUDE_FROM_ALL src/services/bili_activity_display_fixture.c)
        target_include_directories(vr_bili_activity_display_fixture_core PUBLIC include)
        target_link_libraries(vr_bili_activity_display_fixture_core PUBLIC vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bili_activity_display_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bili_activity_display_fixture EXCLUDE_FROM_ALL tests/bili_activity_display_fixture.c)
        target_link_libraries(vr_bili_activity_display_fixture PRIVATE vr_bili_activity_display_fixture_core)
        target_compile_options(vr_bili_activity_display_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant offline content analysis preparation/sanitize, synthetic only.
        add_library(vr_publication_analysis_core STATIC EXCLUDE_FROM_ALL src/services/publication_analysis_core.c)
        target_include_directories(vr_publication_analysis_core PUBLIC include)
        target_link_libraries(vr_publication_analysis_core PUBLIC vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_publication_analysis_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_publication_analysis_fixture EXCLUDE_FROM_ALL tests/publication_analysis_fixture.c)
        target_link_libraries(vr_publication_analysis_fixture PRIVATE vr_publication_analysis_core)
        target_compile_options(vr_publication_analysis_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant offline tag resolution/provenance core, synthetic fixture only.
        add_library(vr_bilibili_tag_resolution_core STATIC EXCLUDE_FROM_ALL src/services/bilibili_tag_resolution_core.c)
        target_include_directories(vr_bilibili_tag_resolution_core PUBLIC include)
        target_link_libraries(vr_bilibili_tag_resolution_core PUBLIC vr_json vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_bilibili_tag_resolution_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_bilibili_tag_resolution_fixture EXCLUDE_FROM_ALL tests/bilibili_tag_resolution_fixture.c)
        target_link_libraries(vr_bilibili_tag_resolution_fixture PRIVATE vr_bilibili_tag_resolution_core)
        target_compile_options(vr_bilibili_tag_resolution_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant offline review window/response core, synthetic fixture only.
        add_library(vr_publish_review_model_core STATIC EXCLUDE_FROM_ALL src/services/publish_review_model_core.c)
        target_include_directories(vr_publish_review_model_core PUBLIC include)
        target_link_libraries(vr_publish_review_model_core PUBLIC vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_publish_review_model_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_publish_review_model_fixture EXCLUDE_FROM_ALL tests/publish_review_model_fixture.c)
        target_link_libraries(vr_publish_review_model_fixture PRIVATE vr_publish_review_model_core)
        target_compile_options(vr_publish_review_model_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant hypothetical publish batch/task aggregate display labels.
        add_library(vr_publish_batch_aggregate_fixture_core STATIC EXCLUDE_FROM_ALL src/services/publish_batch_aggregate_fixture.c)
        target_include_directories(vr_publish_batch_aggregate_fixture_core PUBLIC include)
        target_link_libraries(vr_publish_batch_aggregate_fixture_core PUBLIC vr_yyjson)
        target_compile_options(vr_publish_batch_aggregate_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_publish_batch_aggregate_fixture EXCLUDE_FROM_ALL tests/publish_batch_aggregate_fixture.c)
        target_link_libraries(vr_publish_batch_aggregate_fixture PRIVATE vr_publish_batch_aggregate_fixture_core)
        target_compile_options(vr_publish_batch_aggregate_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant hypothetical supplied-order publish coverage display.
        add_library(vr_publish_batch_coverage_fixture_core STATIC EXCLUDE_FROM_ALL src/services/publish_batch_coverage_fixture.c)
        target_include_directories(vr_publish_batch_coverage_fixture_core PUBLIC include)
        target_link_libraries(vr_publish_batch_coverage_fixture_core PUBLIC vr_yyjson)
        target_compile_options(vr_publish_batch_coverage_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_publish_batch_coverage_fixture EXCLUDE_FROM_ALL tests/publish_batch_coverage_fixture.c)
        target_link_libraries(vr_publish_batch_coverage_fixture PRIVATE vr_publish_batch_coverage_fixture_core)
        target_compile_options(vr_publish_batch_coverage_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant hypothetical terminal storage numeric report, no cleanup operation.
        add_library(vr_terminal_report_fixture_core STATIC EXCLUDE_FROM_ALL src/services/terminal_report_fixture.c)
        target_include_directories(vr_terminal_report_fixture_core PUBLIC include)
        target_link_libraries(vr_terminal_report_fixture_core PUBLIC vr_yyjson)
        target_compile_options(vr_terminal_report_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_terminal_report_fixture EXCLUDE_FROM_ALL tests/terminal_report_fixture.c)
        target_link_libraries(vr_terminal_report_fixture PRIVATE vr_terminal_report_fixture_core)
        target_compile_options(vr_terminal_report_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant hypothetical workdir display report overlay, no operation.
        add_library(vr_workdir_report_fixture_core STATIC EXCLUDE_FROM_ALL src/services/workdir_report_fixture.c)
        target_include_directories(vr_workdir_report_fixture_core PUBLIC include)
        target_link_libraries(vr_workdir_report_fixture_core PUBLIC vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_workdir_report_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_workdir_report_fixture EXCLUDE_FROM_ALL tests/workdir_report_fixture.c)
        target_link_libraries(vr_workdir_report_fixture PRIVATE vr_workdir_report_fixture_core)
        target_compile_options(vr_workdir_report_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant fictional SAU post-observation labels, no actual check.
        add_library(vr_sau_check_label_fixture_core STATIC EXCLUDE_FROM_ALL src/services/sau_check_label_fixture.c)
        target_include_directories(vr_sau_check_label_fixture_core PUBLIC include)
        target_compile_options(vr_sau_check_label_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_check_label_fixture EXCLUDE_FROM_ALL tests/sau_check_label_fixture.c)
        target_link_libraries(vr_sau_check_label_fixture PRIVATE vr_sau_check_label_fixture_core vr_yyjson)
        target_compile_options(vr_sau_check_label_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant fictional SAU post-observation labels, no actual login or saved account.
        add_library(vr_sau_login_label_fixture_core STATIC EXCLUDE_FROM_ALL src/services/sau_login_label_fixture.c)
        target_include_directories(vr_sau_login_label_fixture_core PUBLIC include)
        target_compile_options(vr_sau_login_label_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_login_label_fixture EXCLUDE_FROM_ALL tests/sau_login_label_fixture.c)
        target_link_libraries(vr_sau_login_label_fixture PRIVATE vr_sau_login_label_fixture_core vr_yyjson)
        target_compile_options(vr_sau_login_label_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # ASR successful response normalization only; no transport/audio.
        add_library(vr_subtitle_asr_success STATIC EXCLUDE_FROM_ALL src/services/subtitle_asr_success.c)
        target_include_directories(vr_subtitle_asr_success PUBLIC include)
        target_link_libraries(vr_subtitle_asr_success PUBLIC vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_subtitle_asr_success PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_asr_success_fixture EXCLUDE_FROM_ALL tests/subtitle_asr_success_fixture.c)
        target_link_libraries(vr_subtitle_asr_success_fixture PRIVATE vr_subtitle_asr_success)
        target_compile_options(vr_subtitle_asr_success_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant selective subtitle merge only, no worker or storage.
        add_library(vr_subtitle_selective_merge STATIC EXCLUDE_FROM_ALL src/services/subtitle_selective_merge.c)
        target_include_directories(vr_subtitle_selective_merge PUBLIC include)
        target_link_libraries(vr_subtitle_selective_merge PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC)
        target_compile_options(vr_subtitle_selective_merge PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_selective_merge_fixture EXCLUDE_FROM_ALL tests/subtitle_selective_merge_fixture.c)
        target_link_libraries(vr_subtitle_selective_merge_fixture PRIVATE vr_subtitle_selective_merge)
        target_compile_options(vr_subtitle_selective_merge_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant fictional predecoded Index-Echo text diagnostics.
        add_library(vr_echo_text_diagnostics STATIC EXCLUDE_FROM_ALL src/services/echo_text_diagnostics.c)
        target_include_directories(vr_echo_text_diagnostics PUBLIC include)
        target_link_libraries(vr_echo_text_diagnostics PUBLIC vr_yyjson vr_app m)
        target_compile_options(vr_echo_text_diagnostics PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-ffp-contract=off>)
        add_executable(vr_echo_text_diagnostics_fixture EXCLUDE_FROM_ALL tests/echo_text_diagnostics_fixture.c)
        target_link_libraries(vr_echo_text_diagnostics_fixture PRIVATE vr_echo_text_diagnostics)
        target_compile_options(vr_echo_text_diagnostics_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant fictional native dubbing progress/sample/display projection.
        add_library(vr_dubbing_progress_projection STATIC EXCLUDE_FROM_ALL src/services/dubbing_progress_projection.c)
        target_include_directories(vr_dubbing_progress_projection PUBLIC include)
        target_link_libraries(vr_dubbing_progress_projection PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC m)
        target_compile_options(vr_dubbing_progress_projection PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-ffp-contract=off>)
        add_executable(vr_dubbing_progress_projection_fixture EXCLUDE_FROM_ALL tests/dubbing_progress_projection_fixture.c)
        target_link_libraries(vr_dubbing_progress_projection_fixture PRIVATE vr_dubbing_progress_projection)
        target_compile_options(vr_dubbing_progress_projection_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic P2 timeline lexical diagnostic (no admission).
        add_library(vr_p2_quality_report STATIC EXCLUDE_FROM_ALL src/services/p2_quality_report.c)
        target_include_directories(vr_p2_quality_report PUBLIC include)
        target_link_libraries(vr_p2_quality_report PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC m)
        target_compile_options(vr_p2_quality_report PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-ffp-contract=off>)
        add_executable(vr_p2_quality_report_fixture EXCLUDE_FROM_ALL tests/p2_quality_report_fixture.c)
        target_link_libraries(vr_p2_quality_report_fixture PRIVATE vr_p2_quality_report)
        target_compile_options(vr_p2_quality_report_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_render_memory_sample_test EXCLUDE_FROM_ALL tests/render_memory_sample.c)
        target_link_libraries(vr_render_memory_sample_test PRIVATE vr_services)
        add_executable(vr_render_retry_test EXCLUDE_FROM_ALL tests/render_retry.c)
        target_link_libraries(vr_render_retry_test PRIVATE vr_services)
        # Dormant pure synthetic local render policy DTO and selection.
        add_library(vr_local_render_policy STATIC EXCLUDE_FROM_ALL src/services/local_render_policy.c)
        target_include_directories(vr_local_render_policy PUBLIC include)
        target_link_libraries(vr_local_render_policy PUBLIC vr_yyjson vr_app)
        target_compile_options(vr_local_render_policy PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_library(vr_local_device_profiles_draft STATIC EXCLUDE_FROM_ALL src/services/local_device_profiles_draft.c)
        target_link_libraries(vr_local_device_profiles_draft PUBLIC vr_services vr_local_render_policy)
        target_compile_options(vr_local_device_profiles_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_local_render_policy_fixture EXCLUDE_FROM_ALL tests/local_render_policy_fixture.c)
        target_link_libraries(vr_local_render_policy_fixture PRIVATE vr_local_render_policy)
        target_compile_options(vr_local_render_policy_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant pure synthetic render ASS event-cache eligibility/planning.
        add_executable(vr_render_event_cache_fixture EXCLUDE_FROM_ALL tests/render_event_cache_fixture.c)
        target_link_libraries(vr_render_event_cache_fixture PRIVATE vr_services)
        target_compile_options(vr_render_event_cache_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant pure synthetic adaptive subtitle readability.
        add_executable(vr_subtitle_readability_fixture EXCLUDE_FROM_ALL tests/subtitle_readability_fixture.c)
        target_link_libraries(vr_subtitle_readability_fixture PRIVATE vr_services)
        target_compile_options(vr_subtitle_readability_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant virtual Echo metadata only, no output approval/runtime linkage.
        add_library(vr_echo_virtual_metadata STATIC EXCLUDE_FROM_ALL src/services/echo_virtual_metadata.c)
        target_include_directories(vr_echo_virtual_metadata PUBLIC include)
        target_link_libraries(vr_echo_virtual_metadata PUBLIC vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_echo_virtual_metadata PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -ffp-contract=off)
        add_executable(vr_echo_virtual_metadata_fixture EXCLUDE_FROM_ALL tests/echo_virtual_metadata_fixture.c)
        target_link_libraries(vr_echo_virtual_metadata_fixture PRIVATE vr_echo_virtual_metadata)
        target_compile_options(vr_echo_virtual_metadata_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        # Dormant synthetic semantic grouping, no ASR or worker linkage.
        add_library(vr_subtitle_asr_semantic STATIC EXCLUDE_FROM_ALL src/services/subtitle_asr_semantic.c)
        target_include_directories(vr_subtitle_asr_semantic PUBLIC include)
        target_link_libraries(vr_subtitle_asr_semantic PUBLIC PkgConfig::ICU_UC m)
        target_compile_options(vr_subtitle_asr_semantic PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -ffp-contract=off)
        add_executable(vr_subtitle_asr_semantic_fixture EXCLUDE_FROM_ALL tests/subtitle_asr_semantic_fixture.c)
        target_link_libraries(vr_subtitle_asr_semantic_fixture PRIVATE vr_subtitle_asr_semantic vr_yyjson)
        target_compile_options(vr_subtitle_asr_semantic_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        # Dormant pure synthetic chunk ASR overlap reconciliation.
        add_library(vr_subtitle_asr_overlap STATIC EXCLUDE_FROM_ALL src/services/subtitle_asr_overlap.c)
        target_include_directories(vr_subtitle_asr_overlap PUBLIC include)
        target_link_libraries(vr_subtitle_asr_overlap PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC m)
        target_compile_options(vr_subtitle_asr_overlap PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_asr_overlap_fixture EXCLUDE_FROM_ALL tests/subtitle_asr_overlap_fixture.c)
        target_link_libraries(vr_subtitle_asr_overlap_fixture PRIVATE vr_subtitle_asr_overlap)
        target_compile_options(vr_subtitle_asr_overlap_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant pure synthetic ASS video layout, qualified Unicode only.
        add_library(vr_subtitle_ass_layout STATIC EXCLUDE_FROM_ALL src/services/subtitle_ass_layout.c)
        target_include_directories(vr_subtitle_ass_layout PUBLIC include)
        target_link_libraries(vr_subtitle_ass_layout PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC m)
        target_compile_options(vr_subtitle_ass_layout PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_ass_layout_fixture EXCLUDE_FROM_ALL tests/subtitle_ass_layout_fixture.c)
        target_link_libraries(vr_subtitle_ass_layout_fixture PRIVATE vr_subtitle_ass_layout)
        target_compile_options(vr_subtitle_ass_layout_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant canonical SRT codec, synthetic text only.
        add_library(vr_subtitle_srt_codec STATIC EXCLUDE_FROM_ALL src/services/subtitle_srt_codec.c)
        target_include_directories(vr_subtitle_srt_codec PUBLIC include)
        target_link_libraries(vr_subtitle_srt_codec PUBLIC vr_yyjson vr_app vr_crypto PkgConfig::ICU_UC)
        target_compile_options(vr_subtitle_srt_codec PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_srt_codec_fixture EXCLUDE_FROM_ALL tests/subtitle_srt_codec_fixture.c)
        target_link_libraries(vr_subtitle_srt_codec_fixture PRIVATE vr_subtitle_srt_codec)
        target_compile_options(vr_subtitle_srt_codec_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant pure synthetic ASR speech span timing/refinement only.
        add_library(vr_subtitle_asr_timing STATIC EXCLUDE_FROM_ALL src/services/subtitle_asr_timing.c)
        target_include_directories(vr_subtitle_asr_timing PUBLIC include)
        target_link_libraries(vr_subtitle_asr_timing PUBLIC vr_yyjson vr_app)
        target_compile_options(vr_subtitle_asr_timing PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_asr_timing_fixture EXCLUDE_FROM_ALL tests/subtitle_asr_timing_fixture.c)
        target_link_libraries(vr_subtitle_asr_timing_fixture PRIVATE vr_subtitle_asr_timing)
        target_compile_options(vr_subtitle_asr_timing_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic YouTube caption metadata track selection only.
        add_library(vr_subtitle_caption_selection STATIC EXCLUDE_FROM_ALL src/services/subtitle_caption_selection.c)
        target_include_directories(vr_subtitle_caption_selection PUBLIC include)
        target_link_libraries(vr_subtitle_caption_selection PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC)
        target_compile_options(vr_subtitle_caption_selection PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_caption_selection_fixture EXCLUDE_FROM_ALL tests/subtitle_caption_selection_fixture.c)
        target_link_libraries(vr_subtitle_caption_selection_fixture PRIVATE vr_subtitle_caption_selection)
        target_compile_options(vr_subtitle_caption_selection_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant synthetic YouTube Home display history and options diagnostics.
        add_library(vr_youtube_home_history_fixture_core STATIC EXCLUDE_FROM_ALL src/services/youtube_home_history_fixture.c)
        target_include_directories(vr_youtube_home_history_fixture_core PUBLIC include)
        target_link_libraries(vr_youtube_home_history_fixture_core PUBLIC vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_youtube_home_history_fixture_core PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_youtube_home_history_fixture EXCLUDE_FROM_ALL tests/youtube_home_history_fixture.c)
        target_link_libraries(vr_youtube_home_history_fixture PRIVATE vr_youtube_home_history_fixture_core)
        target_compile_options(vr_youtube_home_history_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        # Dormant legacy seconds snapshot conversion, synthetic fixture only.
        add_library(vr_subtitle_legacy_cues STATIC EXCLUDE_FROM_ALL src/services/subtitle_legacy_cues.c)
        target_include_directories(vr_subtitle_legacy_cues PUBLIC include)
        target_link_libraries(vr_subtitle_legacy_cues PUBLIC vr_yyjson vr_app PkgConfig::ICU_UC m)
        target_compile_options(vr_subtitle_legacy_cues PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_subtitle_legacy_cues_fixture EXCLUDE_FROM_ALL tests/subtitle_legacy_cues_fixture.c)
        target_link_libraries(vr_subtitle_legacy_cues_fixture PRIVATE vr_subtitle_legacy_cues)
        target_compile_options(vr_subtitle_legacy_cues_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_desktop_grants_headers_fixture EXCLUDE_FROM_ALL tests/desktop_grants_headers_fixture.c)
        target_link_libraries(vr_desktop_grants_headers_fixture PRIVATE vr_services vr_external_deps)
        target_compile_options(vr_desktop_grants_headers_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_mixed_fixture_probe EXCLUDE_FROM_ALL tests/sau_mixed_fixture_probe.c)
        target_compile_options(vr_sau_mixed_fixture_probe PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_login_cancel_driver EXCLUDE_FROM_ALL tests/sau_login_cancel_driver.c)
        target_link_libraries(vr_sau_login_cancel_driver PRIVATE vr_services)
        target_compile_options(vr_sau_login_cancel_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_account_disable_driver EXCLUDE_FROM_ALL tests/sau_account_disable_driver.c)
        target_link_libraries(vr_sau_account_disable_driver PRIVATE vr_services)
        target_compile_options(vr_sau_account_disable_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_login_start_driver EXCLUDE_FROM_ALL tests/sau_login_start_driver.c)
        target_link_libraries(vr_sau_login_start_driver PRIVATE vr_services)
        target_compile_options(vr_sau_login_start_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_direct_intake_driver EXCLUDE_FROM_ALL tests/sau_direct_intake_driver.c)
        target_link_libraries(vr_sau_direct_intake_driver PRIVATE vr_services)
        target_compile_options(vr_sau_direct_intake_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_sau_mixed_admission_driver EXCLUDE_FROM_ALL tests/sau_mixed_admission_driver.c)
        target_link_libraries(vr_sau_mixed_admission_driver PRIVATE vr_services)
        target_compile_options(vr_sau_mixed_admission_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_publish_parent_settle_fixture EXCLUDE_FROM_ALL tests/publish_parent_settle_fixture.c)
        target_link_libraries(vr_publish_parent_settle_fixture PRIVATE vr_services vr_yyjson vr_publish_batch_aggregate_fixture_core)
        target_compile_options(vr_publish_parent_settle_fixture PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
        add_executable(vr_manual_publish_admission_driver EXCLUDE_FROM_ALL tests/manual_publish_admission_driver.c)
        target_link_libraries(vr_manual_publish_admission_driver PRIVATE vr_services)
        target_compile_options(vr_manual_publish_admission_driver PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    endif()
    add_executable(vr_agent_runtime_fixture tests/agent_runtime_fixture.c)
    target_link_libraries(vr_agent_runtime_fixture PRIVATE vr_services Threads::Threads)
    target_compile_options(vr_agent_runtime_fixture PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_test(NAME agent_runtime_disabled COMMAND vr_agent_runtime_fixture)
    add_executable(vr_agent_verification_test tests/agent_verification.c)
    target_link_libraries(vr_agent_verification_test PRIVATE vr_services)
    target_compile_options(vr_agent_verification_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    if(VR_WITH_PRIVATE_SAU_DELETE_PROXY)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            message(FATAL_ERROR "Private SAU DELETE proxy requires Linux accepted-socket semantics")
        endif()
        set(VR_SAU_DELETE_PROXY_LLHTTP_VERSION "" CACHE STRING "Exact reviewed llhttp version for private orchestrator SAU DELETE")
        if(NOT VR_SAU_DELETE_PROXY_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Select exact reviewed VR_SAU_DELETE_PROXY_LLHTTP_VERSION")
        endif()
        pkg_check_modules(SAU_DELETE_PROXY_LLHTTP REQUIRED IMPORTED_TARGET "libllhttp=${VR_SAU_DELETE_PROXY_LLHTTP_VERSION}")
        add_executable(vr_sau_delete_proxy_private EXCLUDE_FROM_ALL
            src/services/sau_account_disable_h1.c src/services/sau_delete_proxy_transport.c
            src/services/sau_delete_proxy_main.c src/infra/net/curl_runtime.c)
        target_compile_definitions(vr_sau_delete_proxy_private PRIVATE VR_PRIVATE_SAU_DELETE_PROXY=1)
        target_link_libraries(vr_sau_delete_proxy_private PRIVATE vr_app vr_crypto vr_json
            vr_external_deps PkgConfig::SAU_DELETE_PROXY_LLHTTP Threads::Threads)
        target_compile_options(vr_sau_delete_proxy_private PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_PRIVATE_SAU_DISABLE_H1)
        set(VR_SAU_DISABLE_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp version for private SAU DELETE")
        if(NOT VR_SAU_DISABLE_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Select exact reviewed VR_SAU_DISABLE_LLHTTP_VERSION")
        endif()
        pkg_check_modules(SAU_DISABLE_LLHTTP REQUIRED IMPORTED_TARGET "libllhttp=${VR_SAU_DISABLE_LLHTTP_VERSION}")
        add_library(vr_sau_disable_h1 STATIC EXCLUDE_FROM_ALL src/services/sau_account_disable_h1.c)
        target_link_libraries(vr_sau_disable_h1 PRIVATE vr_auth vr_crypto PkgConfig::LIBPQ PkgConfig::SAU_DISABLE_LLHTTP vr_app)
        target_compile_options(vr_sau_disable_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_sau_disable_h1_driver EXCLUDE_FROM_ALL tests/sau_account_disable_h1_driver.c)
        target_link_libraries(vr_sau_disable_h1_driver PRIVATE vr_sau_disable_h1)
        target_compile_options(vr_sau_disable_h1_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_PRIVATE_WHISPER_DELETE_H1)
        set(VR_WHISPER_DELETE_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp version for private Whisper DELETE")
        if(NOT VR_WHISPER_DELETE_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Select exact reviewed VR_WHISPER_DELETE_LLHTTP_VERSION")
        endif()
        pkg_check_modules(WHISPER_DELETE_LLHTTP REQUIRED IMPORTED_TARGET "libllhttp=${VR_WHISPER_DELETE_LLHTTP_VERSION}")
        # No vr_services dependency: compile the deliberately isolated owner
        # implementation once. Target-local flags cannot activate normal LWS,
        # the default hard-off model delete TU, or other model operations.
        add_library(vr_private_whisper_delete_core STATIC EXCLUDE_FROM_ALL
            src/services/model_fs_owner.c src/services/model_fs_domain.c
            src/services/subtitle_model_delete_draft.c src/services/management.c)
        target_include_directories(vr_private_whisper_delete_core PRIVATE include)
        target_compile_definitions(vr_private_whisper_delete_core PRIVATE
            VR_WITH_UNQUALIFIED_MODEL_FS_OWNER=1 VR_WITH_MANAGED_MODEL_DOMAIN=1
            VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR=1)
        target_link_libraries(vr_private_whisper_delete_core PRIVATE vr_app vr_db vr_crypto vr_json
            PkgConfig::ICU_UC CURL::libcurl OpenSSL::Crypto Threads::Threads)
        target_compile_options(vr_private_whisper_delete_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_library(vr_private_whisper_delete_h1 STATIC EXCLUDE_FROM_ALL src/services/private_whisper_delete_h1.c)
        target_link_libraries(vr_private_whisper_delete_h1 PRIVATE vr_private_whisper_delete_core vr_app vr_crypto
            Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_whisper_delete_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_private_whisper_delete_owner_driver EXCLUDE_FROM_ALL tests/private_whisper_delete_owner_driver.c)
        target_link_libraries(vr_private_whisper_delete_owner_driver PRIVATE vr_private_whisper_delete_h1 vr_app)
        target_compile_options(vr_private_whisper_delete_owner_driver PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        # Same raw receiver and typed admission, no owner or filesystem effect.
        add_executable(vr_private_whisper_delete_frame_test EXCLUDE_FROM_ALL
            tests/private_whisper_delete_frame.c src/services/private_whisper_delete_h1.c)
        target_compile_definitions(vr_private_whisper_delete_frame_test PRIVATE VR_PRIVATE_WHISPER_DELETE_FRAME_FIXTURE=1)
        target_link_libraries(vr_private_whisper_delete_frame_test PRIVATE vr_private_whisper_delete_core vr_app vr_crypto
            Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_whisper_delete_frame_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    endif()
    if(VR_WITH_H1_OWNED_RECOMMEND_DRAFT)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            message(FATAL_ERROR "Owned H1 admission requires Linux accepted-socket semantics")
        endif()
        set(VR_H1_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp package version")
        if(NOT VR_H1_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Set VR_H1_LLHTTP_VERSION to the reviewed exact libllhttp version")
        endif()
        pkg_check_modules(LLHTTP_H1 REQUIRED IMPORTED_TARGET "libllhttp=${VR_H1_LLHTTP_VERSION}")
        add_library(vr_h1_owned_recommend_draft STATIC EXCLUDE_FROM_ALL src/services/h1_owned_recommend.c)
        target_link_libraries(vr_h1_owned_recommend_draft PRIVATE vr_services PkgConfig::LLHTTP_H1 Threads::Threads)
        target_compile_options(vr_h1_owned_recommend_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        if(VR_WITH_H1_RECOMMEND_FIXED_CORE_DRAFT)
            include(cmake/H1RecommendFixedCore.cmake)
        endif()
    endif()
    if(VR_WITH_PRIVATE_SAU_IMPORT_PROXY)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            message(FATAL_ERROR "Private SAU import proxy requires Linux accepted-socket semantics")
        endif()
        set(VR_SAU_IMPORT_PROXY_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp package version for SAU import proxy")
        if(NOT VR_SAU_IMPORT_PROXY_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Set VR_SAU_IMPORT_PROXY_LLHTTP_VERSION to exact reviewed libllhttp version")
        endif()
        pkg_check_modules(SAU_IMPORT_PROXY_LLHTTP REQUIRED IMPORTED_TARGET "libllhttp=${VR_SAU_IMPORT_PROXY_LLHTTP_VERSION}")
        add_executable(vr_sau_import_proxy_private EXCLUDE_FROM_ALL
            src/services/sau_h1_import.c src/services/sau_import_proxy_main.c
            src/services/sau_delete_proxy_transport.c src/services/sau_config_policy.c src/services/sau_canonical_policy.c)
        target_compile_definitions(vr_sau_import_proxy_private PRIVATE VR_PRIVATE_SAU_IMPORT_PROXY=1)
        target_link_libraries(vr_sau_import_proxy_private PRIVATE vr_services vr_yyjson
            vr_external_deps PkgConfig::SAU_IMPORT_PROXY_LLHTTP Threads::Threads)
        target_compile_options(vr_sau_import_proxy_private PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_SAU_H1_IMPORT_PRIVATE)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            message(FATAL_ERROR "Owned SAU import requires Linux accepted-socket semantics")
        endif()
        set(VR_SAU_LLHTTP_VERSION "" CACHE STRING "Exact reviewed libllhttp package version for SAU")
        if(NOT VR_SAU_LLHTTP_VERSION MATCHES "^[0-9]+[.][0-9]+[.][0-9]+$")
            message(FATAL_ERROR "Set VR_SAU_LLHTTP_VERSION to the reviewed exact libllhttp version")
        endif()
        pkg_check_modules(LLHTTP_SAU REQUIRED IMPORTED_TARGET "libllhttp=${VR_SAU_LLHTTP_VERSION}")
        add_executable(vr_sau_h1_import_private EXCLUDE_FROM_ALL
            src/services/sau_h1_import.c src/services/sau_h1_import_main.c
            src/services/sau_config_policy.c src/services/sau_canonical_policy.c
            src/infra/db/sau_import_owned.c)
        target_compile_definitions(vr_sau_h1_import_private PRIVATE VR_SAU_H1_IMPORT_PRIVATE=1)
        target_link_libraries(vr_sau_h1_import_private PRIVATE vr_services vr_yyjson
            vr_external_deps PkgConfig::LLHTTP_SAU Threads::Threads)
        target_compile_options(vr_sau_h1_import_private PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_PRIVATE_EMBEDDING_DELETE_H1)
        # Separate owner archive, never co-linked with the Whisper core.
        # Same journal implementation, distinct domain kind and actual
        # translate settings snapshot. Normal LWS remains hard-off.
        add_library(vr_private_embedding_delete_core STATIC EXCLUDE_FROM_ALL
            src/services/model_fs_owner.c src/services/model_fs_domain.c
            src/services/subtitle_model_delete_draft.c src/services/management.c
            src/services/model_snapshot_settings_private.c)
        target_include_directories(vr_private_embedding_delete_core PRIVATE include)
        target_compile_definitions(vr_private_embedding_delete_core PRIVATE
            VR_WITH_UNQUALIFIED_MODEL_FS_OWNER=1 VR_WITH_MANAGED_MODEL_DOMAIN=1
            VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR=1 VR_PRIVATE_EMBEDDING_DELETE_OPERATOR=1)
        target_link_libraries(vr_private_embedding_delete_core PRIVATE vr_app vr_db vr_crypto vr_json
            PkgConfig::ICU_UC PkgConfig::LIBPQ CURL::libcurl OpenSSL::Crypto Threads::Threads)
        target_compile_options(vr_private_embedding_delete_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_library(vr_private_embedding_delete_h1 STATIC EXCLUDE_FROM_ALL src/services/private_whisper_delete_h1.c)
        target_compile_definitions(vr_private_embedding_delete_h1 PUBLIC VR_PRIVATE_EMBEDDING_DELETE_OPERATOR=1)
        target_link_libraries(vr_private_embedding_delete_h1 PRIVATE vr_private_embedding_delete_core vr_app vr_crypto
            Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_embedding_delete_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_private_embedding_delete_frame_test EXCLUDE_FROM_ALL
            tests/private_embedding_delete_frame.c src/services/private_whisper_delete_h1.c)
        target_compile_definitions(vr_private_embedding_delete_frame_test PRIVATE VR_PRIVATE_WHISPER_DELETE_FRAME_FIXTURE=1 VR_PRIVATE_EMBEDDING_DELETE_OPERATOR=1)
        target_link_libraries(vr_private_embedding_delete_frame_test PRIVATE vr_private_embedding_delete_core vr_app vr_crypto
            Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_embedding_delete_frame_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    endif()
    if(VR_WITH_PRIVATE_WHISPER_DOWNLOAD_H1)
        # A separate isolated archive reuses the actual supervised domain
        # and journal writer. No vr_services, generic provider, embedding
        # write, raw HF URL or normal route flags are enabled here.
        add_library(vr_private_whisper_download_core STATIC EXCLUDE_FROM_ALL
            src/services/model_snapshot_operator.c src/services/model_snapshot_staging.c
            src/services/model_snapshot_settings_private.c src/services/whisper_snapshot_control.c
            src/services/snapshot_request_tuple.c src/services/subtitle_model_download_test.c
            src/services/embedding_manifest_fixture.c src/services/subtitle_remote_models.c
            src/services/catalog_dns.c src/infra/net/curl_runtime.c)
        target_include_directories(vr_private_whisper_download_core PRIVATE include)
        target_compile_definitions(vr_private_whisper_download_core PRIVATE
            VR_MODEL_DOMAIN_HF_ONLY=1 VR_WITH_MANAGED_MODEL_DOMAIN=1
            VR_WITH_UNQUALIFIED_MODEL_FS_OWNER=1 VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR=1
            VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING=1 VR_WITH_UNQUALIFIED_HF_STREAM=1
            VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD=1 VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS=1)
        target_link_libraries(vr_private_whisper_download_core PRIVATE vr_private_whisper_delete_core
            vr_app vr_db vr_crypto vr_json vr_yyjson PkgConfig::ICU_UC PkgConfig::LIBPQ
            CURL::libcurl OpenSSL::Crypto Threads::Threads)
        target_compile_options(vr_private_whisper_download_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_library(vr_private_whisper_download_h1 STATIC EXCLUDE_FROM_ALL src/services/private_whisper_download_h1.c)
        target_link_libraries(vr_private_whisper_download_h1 PRIVATE vr_private_whisper_download_core
            vr_private_whisper_delete_core vr_app vr_crypto vr_json Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_whisper_download_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_private_whisper_download_frame_test EXCLUDE_FROM_ALL
            tests/private_whisper_download_frame.c src/services/private_whisper_download_h1.c)
        target_compile_definitions(vr_private_whisper_download_frame_test PRIVATE VR_PRIVATE_WHISPER_DOWNLOAD_FRAME_FIXTURE=1)
        target_link_libraries(vr_private_whisper_download_frame_test PRIVATE vr_private_whisper_download_core
            vr_private_whisper_delete_core vr_app vr_crypto vr_json Threads::Threads PkgConfig::WHISPER_DELETE_LLHTTP)
        target_compile_options(vr_private_whisper_download_frame_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    endif()
    if(VR_WITH_H1_BROWSER_READ_DRAFT)
        pkg_check_modules(LIBEVENT_H1 REQUIRED IMPORTED_TARGET libevent)
        add_library(vr_h1_browser_read_draft STATIC EXCLUDE_FROM_ALL src/services/h1_browser_read_draft.c)
        target_link_libraries(vr_h1_browser_read_draft PRIVATE vr_services PkgConfig::LIBEVENT_H1)
        target_compile_options(vr_h1_browser_read_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_EGRESS_FETCH_CONTRACT_TEST)
        add_executable(vr_youtube_subscription_worker_test EXCLUDE_FROM_ALL
            tests/youtube_subscription_worker.c)
        target_include_directories(vr_youtube_subscription_worker_test PRIVATE src/services)
        target_link_libraries(vr_youtube_subscription_worker_test PRIVATE vr_services)
        target_link_options(vr_youtube_subscription_worker_test PRIVATE
            LINKER:--wrap=vr_catalog_dns_resolve LINKER:--wrap=vr_youtube_direct_rss_transport
            LINKER:--wrap=vr_source_provider_decode LINKER:--wrap=vr_db_transaction_query
            LINKER:--wrap=vr_db_transaction_commit LINKER:--wrap=clock_nanosleep LINKER:--wrap=clock_gettime)
        target_compile_options(vr_youtube_subscription_worker_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        add_executable(vr_source_tick_test EXCLUDE_FROM_ALL tests/source_tick.c)
        target_include_directories(vr_source_tick_test PRIVATE src/services)
        target_link_libraries(vr_source_tick_test PRIVATE vr_services)
        target_link_options(vr_source_tick_test PRIVATE LINKER:--wrap=vr_catalog_dns_resolve
            LINKER:--wrap=vr_youtube_direct_rss_transport LINKER:--wrap=vr_db_transaction_commit)
        target_compile_options(vr_source_tick_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        add_executable(vr_youtube_direct_rss_worker_test EXCLUDE_FROM_ALL tests/youtube_direct_rss_worker.c)
        target_include_directories(vr_youtube_direct_rss_worker_test PRIVATE src/services)
        target_link_libraries(vr_youtube_direct_rss_worker_test PRIVATE vr_services)
        target_link_options(vr_youtube_direct_rss_worker_test PRIVATE
            LINKER:--wrap=vr_catalog_dns_resolve LINKER:--wrap=vr_youtube_direct_rss_transport
            LINKER:--wrap=vr_source_provider_decode)
        target_compile_options(vr_youtube_direct_rss_worker_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        add_executable(vr_youtube_direct_flat_worker_test EXCLUDE_FROM_ALL tests/youtube_direct_flat_worker.c)
        target_include_directories(vr_youtube_direct_flat_worker_test PRIVATE src/services)
        target_link_libraries(vr_youtube_direct_flat_worker_test PRIVATE vr_services)
        target_link_options(vr_youtube_direct_flat_worker_test PRIVATE LINKER:--wrap=posix_spawn
            LINKER:--wrap=read LINKER:--wrap=clock_gettime LINKER:--wrap=vr_db_transaction_query)
        target_compile_options(vr_youtube_direct_flat_worker_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        add_executable(vr_youtube_direct_rss_wire_test EXCLUDE_FROM_ALL tests/youtube_direct_rss_wire.c)
        target_include_directories(vr_youtube_direct_rss_wire_test PRIVATE src/services)
        target_link_libraries(vr_youtube_direct_rss_wire_test PRIVATE vr_egress_policy vr_external_deps)
        target_compile_options(vr_youtube_direct_rss_wire_test PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        add_executable(vr_egress_fetch_private_h1 EXCLUDE_FROM_ALL
            src/services/egress_fetch_private_h1.c src/services/egress_fetch_validate_only.c
            src/services/egress_fetch_contract.c src/services/egress_policy.c)
        target_include_directories(vr_egress_fetch_private_h1 PRIVATE include)
        target_link_libraries(vr_egress_fetch_private_h1 PRIVATE
            vr_auth vr_app vr_crypto vr_yyjson PkgConfig::ICU_UC vr_external_deps m)
        target_compile_options(vr_egress_fetch_private_h1 PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_library(vr_egress_fetch_lifecycle_draft STATIC EXCLUDE_FROM_ALL
            src/services/egress_fetch_lifecycle.c src/services/egress_fetch_contract.c
            src/services/egress_fetch_response.c src/services/egress_policy.c
            src/services/youtube_subscription_tick.c src/services/v2_youtube_manual_controller_draft.c)
        target_include_directories(vr_egress_fetch_lifecycle_draft PRIVATE include)
        target_link_libraries(vr_egress_fetch_lifecycle_draft PRIVATE vr_yyjson PkgConfig::ICU_UC OpenSSL::Crypto vr_external_deps m vr_services)
        target_compile_options(vr_egress_fetch_lifecycle_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_library(vr_egress_ingress_draft STATIC EXCLUDE_FROM_ALL src/services/egress_ingress_draft.c)
        target_include_directories(vr_egress_ingress_draft PRIVATE include)
        target_link_libraries(vr_egress_ingress_draft PRIVATE vr_egress_fetch_lifecycle_draft vr_auth vr_crypto vr_yyjson)
        target_compile_options(vr_egress_ingress_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_egress_fetch_contract_test tests/egress_fetch_contract.c src/services/egress_fetch_contract.c)
        target_include_directories(vr_egress_fetch_contract_test PRIVATE include)
        target_link_libraries(vr_egress_fetch_contract_test PRIVATE vr_yyjson PkgConfig::ICU_UC m)
        target_compile_options(vr_egress_fetch_contract_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_egress_fetch_response_test tests/egress_fetch_response.c src/services/egress_fetch_response.c)
        target_include_directories(vr_egress_fetch_response_test PRIVATE include)
        target_link_libraries(vr_egress_fetch_response_test PRIVATE vr_yyjson OpenSSL::Crypto)
        target_compile_options(vr_egress_fetch_response_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_egress_fetch_loopback_test tests/egress_fetch_loopback.c src/services/egress_fetch_contract.c src/services/egress_fetch_response.c)
        target_include_directories(vr_egress_fetch_loopback_test PRIVATE include)
        target_link_libraries(vr_egress_fetch_loopback_test PRIVATE vr_yyjson PkgConfig::ICU_UC OpenSSL::Crypto vr_external_deps m)
        target_compile_options(vr_egress_fetch_loopback_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_egress_fetch_ingress_test tests/egress_fetch_ingress.c tests/egress_fetch_loopback.c src/services/egress_fetch_contract.c src/services/egress_fetch_response.c)
        target_compile_definitions(vr_egress_fetch_ingress_test PRIVATE VR_EGRESS_FIXTURE_LIBRARY)
        target_include_directories(vr_egress_fetch_ingress_test PRIVATE include)
        target_link_libraries(vr_egress_fetch_ingress_test PRIVATE vr_yyjson PkgConfig::ICU_UC OpenSSL::Crypto vr_external_deps Threads::Threads m)
        target_compile_options(vr_egress_fetch_ingress_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_egress_fetch_validate_only_test tests/egress_fetch_validate_only.c src/services/egress_fetch_validate_only.c src/services/egress_fetch_contract.c src/services/egress_policy.c)
        target_include_directories(vr_egress_fetch_validate_only_test PRIVATE include)
        target_link_libraries(vr_egress_fetch_validate_only_test PRIVATE vr_yyjson PkgConfig::ICU_UC vr_external_deps m)
        target_compile_options(vr_egress_fetch_validate_only_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    if(VR_WITH_REALTIME_CONTRACT_TEST)
        add_executable(vr_realtime_contract_test tests/realtime_contract.c src/services/realtime_contract.c)
        target_include_directories(vr_realtime_contract_test PRIVATE include)
        target_link_libraries(vr_realtime_contract_test PRIVATE vr_yyjson PkgConfig::ICU_UC vr_external_deps)
        target_compile_options(vr_realtime_contract_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_realtime_clock_contract_test tests/realtime_clock_fixture.c
            src/services/realtime_clock_contract.c src/services/realtime_contract.c)
        target_include_directories(vr_realtime_clock_contract_test PRIVATE include)
        target_link_libraries(vr_realtime_clock_contract_test PRIVATE vr_yyjson PkgConfig::ICU_UC vr_external_deps)
        target_compile_options(vr_realtime_clock_contract_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_realtime_login_read_fixture EXCLUDE_FROM_ALL tests/realtime_login_read_fixture.c
            src/services/realtime_login_read.c)
        target_include_directories(vr_realtime_login_read_fixture PRIVATE include)
        target_link_libraries(vr_realtime_login_read_fixture PRIVATE vr_db vr_app)
        target_compile_options(vr_realtime_login_read_fixture PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
        add_executable(vr_realtime_ws_fixture_test tests/realtime_ws_fixture.c src/services/realtime_contract.c)
        target_include_directories(vr_realtime_ws_fixture_test PRIVATE include)
        target_link_libraries(vr_realtime_ws_fixture_test PRIVATE vr_yyjson PkgConfig::ICU_UC OpenSSL::Crypto vr_external_deps)
        target_compile_options(vr_realtime_ws_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    endif()
    # Standalone SAU input policy: test-only, never linked into live server.
    add_executable(vr_sau_config_policy_test tests/sau_config_policy.c src/services/sau_config_policy.c)
    target_include_directories(vr_sau_config_policy_test PRIVATE include)
    target_link_libraries(vr_sau_config_policy_test PRIVATE PkgConfig::ICU_UC m)
    target_compile_options(vr_sau_config_policy_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Import shape test has no account storage or live HTTP integration.
    if(VR_WITH_SAU_LOGIN_DRAFT)
        add_executable(vr_sau_login_draft EXCLUDE_FROM_ALL tests/sau_login_draft.c
            src/services/social_accounts.c src/services/sau_login_draft.c)
        target_compile_definitions(vr_sau_login_draft PRIVATE VR_SAU_LOGIN_DRAFT=1 VR_SAU_ACCOUNT_WRITE_DRAFT=1)
        target_link_libraries(vr_sau_login_draft PRIVATE vr_services vr_yyjson vr_external_deps)
        target_compile_options(vr_sau_login_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    if(VR_WITH_SAU_ACCOUNT_WRITE_DRAFT)
        add_executable(vr_sau_account_write_draft EXCLUDE_FROM_ALL
            tests/sau_account_write_draft.c
            src/services/social_accounts.c
            src/services/sau_account_write_draft.c
            src/services/sau_config_policy.c
            src/services/sau_canonical_policy.c)
        target_compile_definitions(vr_sau_account_write_draft PRIVATE VR_SAU_ACCOUNT_WRITE_DRAFT=1)
        target_link_libraries(vr_sau_account_write_draft PRIVATE vr_services vr_yyjson vr_external_deps)
        target_compile_options(vr_sau_account_write_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    add_executable(vr_sau_import_policy_test tests/sau_import_policy.c src/services/sau_import_policy.c)
    target_include_directories(vr_sau_import_policy_test PRIVATE include)
    target_link_libraries(vr_sau_import_policy_test PRIVATE vr_yyjson)
    target_compile_options(vr_sau_import_policy_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Canonicalization unit test with synthetic credentials.
    add_executable(vr_sau_canonical_policy_test tests/sau_canonical_policy.c src/services/sau_canonical_policy.c)
    target_include_directories(vr_sau_canonical_policy_test PRIVATE include)
    target_link_libraries(vr_sau_canonical_policy_test PRIVATE vr_yyjson vr_crypto)
    target_compile_options(vr_sau_canonical_policy_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Configured Intel post-invoke DTO, synthetic returned Values only.
    add_executable(vr_subtitle_intel_projection_test tests/subtitle_intel_projection.c src/services/subtitle_intel_projection.c)
    target_include_directories(vr_subtitle_intel_projection_test PRIVATE include)
    target_link_libraries(vr_subtitle_intel_projection_test PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_subtitle_intel_projection_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Synthetic virtual Whisper upload accounting; no multipart or filesystem.
    add_executable(vr_whisper_upload_wire_test tests/whisper_upload_wire.c src/services/whisper_upload_wire.c)
    target_include_directories(vr_whisper_upload_wire_test PRIVATE include)
    target_link_libraries(vr_whisper_upload_wire_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_whisper_upload_wire_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Synthetic local embedding test post-load receipt; existing pure decoder.
    add_executable(vr_local_embedding_receipt_test tests/local_embedding_receipt.c src/services/local_embedding_receipt.c src/services/subtitle_embedding_vector.c)
    target_include_directories(vr_local_embedding_receipt_test PRIVATE include)
    target_link_libraries(vr_local_embedding_receipt_test PRIVATE vr_json PkgConfig::ICU_UC m)
    target_compile_options(vr_local_embedding_receipt_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Snapshot finalization simulator: abstract virtual tokens only.
    add_executable(vr_model_finalize_virtual_test tests/model_finalize_virtual.c src/services/model_finalize_virtual.c)
    target_include_directories(vr_model_finalize_virtual_test PRIVATE include)
    target_link_libraries(vr_model_finalize_virtual_test PRIVATE vr_yyjson)
    target_compile_options(vr_model_finalize_virtual_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Synthetic snapshot request materialization before any filesystem/URL.
    # Source-only Whisper snapshot tuple/URL control, no default linkage or install.
    add_library(vr_whisper_snapshot_draft STATIC EXCLUDE_FROM_ALL
        src/services/whisper_snapshot_control.c src/services/snapshot_request_tuple.c
        src/services/model_snapshot_staging.c
        src/services/embedding_snapshot_wrapper.c
        src/services/model_fs_owner.c
        src/services/model_snapshot_operator.c
        src/services/model_download_route.c)
    target_include_directories(vr_whisper_snapshot_draft PRIVATE include)
    target_link_libraries(vr_whisper_snapshot_draft PRIVATE vr_services vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_whisper_snapshot_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_snapshot_request_tuple_test tests/snapshot_request_tuple.c src/services/snapshot_request_tuple.c)
    target_include_directories(vr_snapshot_request_tuple_test PRIVATE include)
    target_link_libraries(vr_snapshot_request_tuple_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_snapshot_request_tuple_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # CPU/memory/cgroup/disk-only projection, no runtime HTTP/diagnostic route.
    add_executable(vr_system_resource_local_test tests/system_resource_local.c src/services/system_resource_local.c)
    target_include_directories(vr_system_resource_local_test PRIVATE include)
    target_link_libraries(vr_system_resource_local_test PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_system_resource_local_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Synthetic bounded host-command adapter: not linked to live server.
    add_executable(vr_system_resource_probe_test tests/system_resource_probe.c src/services/system_resource_probe.c)
    target_include_directories(vr_system_resource_probe_test PRIVATE include)
    target_link_libraries(vr_system_resource_probe_test PRIVATE vr_app PkgConfig::ICU_UC Threads::Threads vr_crypto)
    target_compile_options(vr_system_resource_probe_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Synthetic-only GPU DTO projections; no host GPU/command access.
    add_executable(vr_system_resource_gpu_test tests/system_resource_gpu_projection.c src/services/system_resource_gpu_projection.c src/services/system_resource_probe.c)
    target_include_directories(vr_system_resource_gpu_test PRIVATE include)
    target_link_libraries(vr_system_resource_gpu_test PRIVATE vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_compile_options(vr_system_resource_gpu_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Synthetic-only CUDA readiness and Intel setting key projection.
    add_executable(vr_system_resource_readiness_test tests/system_resource_readiness.c src/services/system_resource_readiness.c)
    target_include_directories(vr_system_resource_readiness_test PRIVATE include)
    target_link_libraries(vr_system_resource_readiness_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_system_resource_readiness_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Synthetic-only cache coordinator; no host probe or HTTP/WS.
    add_executable(vr_system_resource_cache_test tests/system_resource_cache.c src/services/system_resource_cache.c)
    target_include_directories(vr_system_resource_cache_test PRIVATE include)
    target_link_libraries(vr_system_resource_cache_test PRIVATE Threads::Threads)
    target_compile_options(vr_system_resource_cache_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Owned public NVIDIA JSON subcache, synthetic callbacks only.
    add_executable(vr_system_resource_owned_nvidia_test tests/system_resource_owned_nvidia.c src/services/system_resource_cache.c)
    target_include_directories(vr_system_resource_owned_nvidia_test PRIVATE include)
    target_link_libraries(vr_system_resource_owned_nvidia_test PRIVATE Threads::Threads)
    target_compile_options(vr_system_resource_owned_nvidia_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Pure synthetic complete public envelope using independent owned NVIDIA JSON cache.
    add_executable(vr_system_resource_cached_envelope_test tests/system_resource_cached_envelope.c
        src/services/system_resource_envelope.c src/services/system_resource_cache.c
        src/services/system_resource_local.c src/services/system_resource_gpu_projection.c
        src/services/system_resource_probe.c src/services/system_resource_readiness.c)
    target_include_directories(vr_system_resource_cached_envelope_test PRIVATE include)
    target_link_libraries(vr_system_resource_cached_envelope_test PRIVATE vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_compile_options(vr_system_resource_cached_envelope_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Synthetic DTO envelope + shared cache, not a live resource route.
    add_executable(vr_system_resource_envelope_test tests/system_resource_envelope.c tests/system_resource_fixture.c
        src/services/system_resource_envelope.c src/services/system_resource_local.c src/services/system_resource_local_collect.c src/services/system_resource_parallelism.c
        src/services/system_resource_gpu_projection.c src/services/system_resource_probe.c
        src/services/system_resource_readiness.c src/services/system_resource_cache.c)
    target_include_directories(vr_system_resource_envelope_test PRIVATE include)
    target_link_libraries(vr_system_resource_envelope_test PRIVATE vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_compile_options(vr_system_resource_envelope_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Separate synthetic LWS listener only in private loopback namespace.
    # Never link to videoroll-c or expose production resource routes.
    add_executable(vr_system_resource_api_fixture_test tests/system_resource_api_fixture.c tests/system_resource_fixture.c
        src/services/system_resource_envelope.c src/services/system_resource_local.c src/services/system_resource_local_collect.c src/services/system_resource_parallelism.c
        src/services/system_resource_gpu_projection.c src/services/system_resource_probe.c
        src/services/system_resource_readiness.c src/services/system_resource_cache.c)
    target_include_directories(vr_system_resource_api_fixture_test PRIVATE include)
    target_link_libraries(vr_system_resource_api_fixture_test PRIVATE vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads vr_external_deps m)
    target_compile_options(vr_system_resource_api_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    # Trusted kernel FD provider; only private namespace identity tests.
    add_executable(vr_system_resource_kernel_fd_test tests/system_resource_kernel_fd.c src/services/system_resource_kernel_fd.c)
    target_include_directories(vr_system_resource_kernel_fd_test PRIVATE include)
    target_compile_options(vr_system_resource_kernel_fd_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Actual pinned kernel local collector, test linker wraps every read
    # with synthetic bytes. Never read host-global metric contents.
    add_executable(vr_system_resource_kernel_collect_test tests/system_resource_local_collect_kernel.c
        src/services/system_resource_local_collect_kernel.c src/services/system_resource_kernel_fd.c
        src/services/system_resource_local_collect.c src/services/system_resource_local.c)
    target_include_directories(vr_system_resource_kernel_collect_test PRIVATE include)
    target_link_libraries(vr_system_resource_kernel_collect_test PRIVATE vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_link_options(vr_system_resource_kernel_collect_test PRIVATE -Wl,--wrap=read)
    target_compile_options(vr_system_resource_kernel_collect_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Owned JSON local cache with genuine pinned FD acquisition, wrapped read only.
    add_executable(vr_system_resource_local_sampler_test tests/system_resource_local_collect_kernel.c
        src/services/system_resource_local_sampler.c src/services/system_resource_cache.c src/services/system_resource_readiness.c
        src/services/system_resource_local_collect_kernel.c src/services/system_resource_kernel_fd.c
        src/services/system_resource_local_collect.c src/services/system_resource_local.c)
    target_include_directories(vr_system_resource_local_sampler_test PRIVATE include)
    target_link_libraries(vr_system_resource_local_sampler_test PRIVATE vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_link_options(vr_system_resource_local_sampler_test PRIVATE -Wl,--wrap=read)
    target_compile_definitions(vr_system_resource_local_sampler_test PRIVATE VR_RESOURCE_OWNED_CACHE_TEST=1)
    target_compile_options(vr_system_resource_local_sampler_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Full owned envelope with actual guarded FD opens and synthetic supplemental inputs only.
    add_executable(vr_system_resource_full_sampler_test tests/system_resource_full_sampler.c
        src/services/system_resource_full_sampler.c src/services/system_resource_local_sampler.c
        src/services/system_resource_cache.c src/services/system_resource_readiness.c
        src/services/system_resource_local_collect_kernel.c src/services/system_resource_kernel_fd.c
        src/services/system_resource_local_collect.c src/services/system_resource_local.c
        src/services/system_resource_envelope.c src/services/system_resource_gpu_projection.c
        src/services/system_resource_probe.c)
    target_include_directories(vr_system_resource_full_sampler_test PRIVATE include)
    target_link_libraries(vr_system_resource_full_sampler_test PRIVATE vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_link_options(vr_system_resource_full_sampler_test PRIVATE -Wl,--wrap=read)
    target_compile_options(vr_system_resource_full_sampler_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Private DB settings loader and cache integration, no live metrics.
    add_executable(vr_system_resource_settings_test tests/system_resource_settings.c
        src/services/system_resource_settings.c src/services/system_resource_local_sampler.c
        src/services/system_resource_cache.c src/services/system_resource_readiness.c
        src/services/system_resource_local_collect_kernel.c src/services/system_resource_kernel_fd.c
        src/services/system_resource_local_collect.c src/services/system_resource_local.c)
    target_include_directories(vr_system_resource_settings_test PRIVATE include)
    target_link_libraries(vr_system_resource_settings_test PRIVATE vr_db vr_app vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_compile_options(vr_system_resource_settings_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Dormant native fixed-file local collector with synthetic fd fixtures.
    add_executable(vr_system_resource_collect_test tests/system_resource_local_collect.c src/services/system_resource_local_collect.c src/services/system_resource_local.c)
    target_include_directories(vr_system_resource_collect_test PRIVATE include)
    target_link_libraries(vr_system_resource_collect_test PRIVATE vr_yyjson PkgConfig::ICU_UC Threads::Threads m)
    target_compile_options(vr_system_resource_collect_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Dormant Linux affinity/cgroup hierarchy estimate, synthetic FD tests.
    add_executable(vr_system_resource_parallelism_test tests/system_resource_parallelism.c src/services/system_resource_parallelism.c)
    target_include_directories(vr_system_resource_parallelism_test PRIVATE include)
    target_link_libraries(vr_system_resource_parallelism_test PRIVATE PkgConfig::ICU_UC)
    target_compile_options(vr_system_resource_parallelism_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    add_executable(vr_native_subtitle_lease_test tests/native_subtitle_lease.c)
    target_link_libraries(vr_native_subtitle_lease_test PRIVATE vr_services)
    target_compile_options(vr_native_subtitle_lease_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    # Dormant read-only synthetic model-delete directory admission; no production linkage.
    add_executable(vr_subtitle_model_delete_fixture_test tests/subtitle_model_delete_fixture.c src/services/subtitle_model_delete_fixture.c)
    target_include_directories(vr_subtitle_model_delete_fixture_test PRIVATE include)
    target_compile_options(vr_subtitle_model_delete_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Pure synthetic embedding model manifest/stream ledger, no filesystem/transport.
    add_executable(vr_embedding_manifest_fixture_test tests/embedding_manifest_fixture.c src/services/embedding_manifest_fixture.c)
    target_include_directories(vr_embedding_manifest_fixture_test PRIVATE include)
    target_link_libraries(vr_embedding_manifest_fixture_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_embedding_manifest_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    add_executable(vr_subtitle_embedding_dir_request_test tests/subtitle_embedding_dir_request.c)
    target_link_libraries(vr_subtitle_embedding_dir_request_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_embedding_dir_request_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    add_library(vr_remote_youtube_ingress_draft STATIC EXCLUDE_FROM_ALL src/services/remote_youtube_ingress.c)
    target_link_libraries(vr_remote_youtube_ingress_draft PRIVATE vr_services)
    target_include_directories(vr_remote_youtube_ingress_draft PRIVATE include)
    target_compile_options(vr_remote_youtube_ingress_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_remote_youtube_request_shape_test tests/remote_youtube_request_shape.c)
    target_link_libraries(vr_remote_youtube_request_shape_test PRIVATE vr_services)
    target_compile_options(vr_remote_youtube_request_shape_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    add_executable(vr_db_pool_quarantine_test EXCLUDE_FROM_ALL tests/db_pool_quarantine.c)
    target_link_libraries(vr_db_pool_quarantine_test PRIVATE vr_db vr_app)
    target_compile_options(vr_db_pool_quarantine_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    add_executable(vr_subtitle_model_proxy_typed_test tests/subtitle_model_proxy_typed.c)
    target_link_libraries(vr_subtitle_model_proxy_typed_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_model_proxy_typed_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    # Dormant synthetic model proxy result projection, strictly test-only.
    add_executable(vr_model_proxy_result_fixture_test tests/model_proxy_result_fixture.c src/services/model_proxy_result_fixture.c)
    target_include_directories(vr_model_proxy_result_fixture_test PRIVATE include)
    target_link_libraries(vr_model_proxy_result_fixture_test PRIVATE vr_yyjson)
    target_compile_options(vr_model_proxy_result_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant virtual embedding outcome ledger, direct pure parser only.
    add_executable(vr_embedding_virtual_receipts_test tests/embedding_virtual_receipts.c src/services/embedding_virtual_receipts.c src/services/subtitle_embedding_vector.c)
    target_include_directories(vr_embedding_virtual_receipts_test PRIVATE include)
    target_link_libraries(vr_embedding_virtual_receipts_test PRIVATE vr_json vr_yyjson)
    target_compile_options(vr_embedding_virtual_receipts_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant synthetic ASR receipt fallback and DTO; no real transport.
    add_executable(vr_asr_virtual_receipts_test tests/asr_virtual_receipts.c src/services/asr_virtual_receipts.c src/services/subtitle_asr_success.c)
    target_include_directories(vr_asr_virtual_receipts_test PRIVATE include)
    target_link_libraries(vr_asr_virtual_receipts_test PRIVATE vr_yyjson PkgConfig::ICU_UC m)
    target_compile_options(vr_asr_virtual_receipts_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant ordered ASR marker option diagnostics, never an actual request.
    add_executable(vr_asr_option_diagnostic_test tests/asr_option_diagnostic.c src/services/asr_option_diagnostic.c)
    target_include_directories(vr_asr_option_diagnostic_test PRIVATE include)
    target_link_libraries(vr_asr_option_diagnostic_test PRIVATE vr_yyjson)
    target_compile_options(vr_asr_option_diagnostic_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant terminal upload marker receipt; reuses pure wire accounting only.
    add_executable(vr_upload_terminal_fixture_test tests/upload_terminal_fixture.c src/services/upload_terminal_fixture.c src/services/whisper_upload_wire.c)
    target_include_directories(vr_upload_terminal_fixture_test PRIVATE include)
    target_link_libraries(vr_upload_terminal_fixture_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_upload_terminal_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant synthetic embedding snapshot composition, no actual operations.
    add_library(vr_embedding_download_draft STATIC EXCLUDE_FROM_ALL
        src/services/subtitle_embedding_download.c src/services/snapshot_request_tuple.c
        src/services/embedding_manifest_fixture.c src/services/model_finalize_virtual.c)
    target_include_directories(vr_embedding_download_draft PRIVATE include)
    target_link_libraries(vr_embedding_download_draft PRIVATE vr_services vr_yyjson PkgConfig::ICU_UC)
    target_link_libraries(vr_whisper_snapshot_draft PRIVATE vr_embedding_download_draft)
    target_compile_options(vr_embedding_download_draft PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes)
    add_executable(vr_embedding_snapshot_composition_test tests/embedding_snapshot_composition.c src/services/embedding_snapshot_composition.c src/services/snapshot_request_tuple.c src/services/embedding_manifest_fixture.c src/services/model_finalize_virtual.c)
    target_include_directories(vr_embedding_snapshot_composition_test PRIVATE include)
    target_link_libraries(vr_embedding_snapshot_composition_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
    target_compile_options(vr_embedding_snapshot_composition_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant non-Echo outer virtual receipt, no service control or side effects.
    add_executable(vr_dubbing_virtual_outer_test tests/dubbing_virtual_outer.c src/services/dubbing_virtual_outer.c)
    target_include_directories(vr_dubbing_virtual_outer_test PRIVATE include)
    target_link_libraries(vr_dubbing_virtual_outer_test PRIVATE vr_yyjson)
    target_compile_options(vr_dubbing_virtual_outer_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Dormant opt-in catalog marker receipt; ordinary configure never extracts.
    if(VR_WITH_CATALOG_PAYLOAD_FIXTURE_TEST)
        include(cmake/CatalogPayloadFixture.cmake)
        add_executable(vr_catalog_virtual_receipts_test tests/catalog_virtual_receipts.c src/services/catalog_virtual_receipts.c)
        target_include_directories(vr_catalog_virtual_receipts_test PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}")
        target_link_libraries(vr_catalog_virtual_receipts_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_catalog_virtual_receipts_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    endif()
    # Dormant opt-in translation receipt; only pure extracted fragments.
    if(VR_WITH_TRANSLATION_RECEIPT_FIXTURE_TEST)
        include(cmake/TranslationReceiptFixture.cmake)
        add_executable(vr_translation_virtual_receipt_test tests/translation_virtual_receipt.c src/services/translation_virtual_receipt.c src/app/error.c)
        target_include_directories(vr_translation_virtual_receipt_test PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}")
        target_link_libraries(vr_translation_virtual_receipt_test PRIVATE vr_yyjson PkgConfig::ICU_UC)
        target_compile_options(vr_translation_virtual_receipt_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    endif()
    # Dormant virtual subtitle job receipt forms; no scheduler/DB/HTTP.
    add_executable(vr_subtitle_job_receipt_fixture_test EXCLUDE_FROM_ALL tests/subtitle_job_receipt_fixture.c src/services/subtitle_job_receipt_fixture.c)
    target_include_directories(vr_subtitle_job_receipt_fixture_test PRIVATE include)
    target_link_libraries(vr_subtitle_job_receipt_fixture_test PRIVATE vr_yyjson)
    target_compile_options(vr_subtitle_job_receipt_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    # Marker-gated private Unix PG no-op rebuild fixture; never link to HTTP.
    add_executable(vr_knowledge_rebuild_noop_fixture_test tests/knowledge_rebuild_noop_fixture.c src/services/knowledge_rebuild_noop_fixture.c)
    target_include_directories(vr_knowledge_rebuild_noop_fixture_test PRIVATE include)
    target_link_libraries(vr_knowledge_rebuild_noop_fixture_test PRIVATE vr_db vr_app vr_yyjson)
    target_compile_options(vr_knowledge_rebuild_noop_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
    add_executable(vr_subtitle_knowledge_rebuild_preflight_test tests/subtitle_knowledge_rebuild_preflight.c)
    target_link_libraries(vr_subtitle_knowledge_rebuild_preflight_test PRIVATE vr_services)
    target_compile_options(vr_subtitle_knowledge_rebuild_preflight_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    add_executable(vr_download_progress_test tests/download_progress.c)
    target_link_libraries(vr_download_progress_test PRIVATE vr_services)
    target_compile_options(vr_download_progress_test PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes;-UNDEBUG>
    )
endif()

# Dormant optional fixture target; no production linkage or install.
if(VR_WITH_WHISPER_ZIP_FIXTURE_TEST)
    find_package(ZLIB REQUIRED)
    add_executable(vr_whisper_zip_fixture_test tests/whisper_zip_fixture.c src/services/whisper_zip_fixture.c)
    target_include_directories(vr_whisper_zip_fixture_test PRIVATE include)
    target_link_libraries(vr_whisper_zip_fixture_test PRIVATE vr_libzip ZLIB::ZLIB)
    target_compile_options(vr_whisper_zip_fixture_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -UNDEBUG)
endif()

add_executable(videoroll-c src/main.c)
target_link_libraries(videoroll-c PRIVATE vr_contracts vr_app vr_json vr_external_deps)
target_compile_definitions(videoroll-c PRIVATE VR_VERSION="${PROJECT_VERSION}")
add_test(NAME contract_audit_report COMMAND videoroll-c contract-audit --json)
set_tests_properties(contract_audit_report PROPERTIES PASS_REGULAR_EXPRESSION "\"verified\":[0-9]+")
if(VR_WITH_BACKEND_LIBRARIES)
    # Match sqlx::migrate!: include each raw migration checksum at build
    # time. Track edits as well as additions/removals; no runtime source tree.
    file(GLOB migration_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../../rust/migrations/*.sql")
    if(NOT migration_files)
        message(FATAL_ERROR "Missing Rust SQL migration sources for standalone preflight")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${migration_files})
    set(migration_rows "")
    set(previous_version 0)
    foreach(migration IN LISTS migration_files)
        get_filename_component(name "${migration}" NAME)
        if(NOT name MATCHES "^([1-9][0-9]*)_[a-zA-Z0-9_]+[.]sql$" OR NOT CMAKE_MATCH_1 GREATER previous_version)
            message(FATAL_ERROR "Unexpected or duplicate migration version: ${name}")
        endif()
        set(previous_version "${CMAKE_MATCH_1}")
        file(SHA384 "${migration}" checksum)
        string(APPEND migration_rows "    {INT64_C(${previous_version}), \"${checksum}\"},\n")
    endforeach()
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/vr_migrations.inc" CONTENT "${migration_rows}")
    target_sources(videoroll-c PRIVATE src/app/standalone_preflight.c src/app/task_ownership.c)
    target_include_directories(videoroll-c PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(videoroll-c PRIVATE VR_HAVE_SQLX_MANIFEST=1)
    add_library(vr_http STATIC src/http/server.c src/http/realtime.c src/http/dictionary_http_stream.c src/http/model_upload_stream.c
        src/services/realtime_contract.c src/services/realtime_clock_contract.c src/services/realtime_login_read.c)
    option(VR_WITH_MODEL_PROXY_PROVIDER_TESTS "Build the offline model proxy diagnostic fixture" OFF)
    if(VR_WITH_MODEL_PROXY_PROVIDER_TESTS)
        add_executable(vr_model_proxy_direct_gate_test EXCLUDE_FROM_ALL tests/model_proxy_direct_gate.c)
        target_link_libraries(vr_model_proxy_direct_gate_test PRIVATE vr_services)
        target_compile_options(vr_model_proxy_direct_gate_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -UNDEBUG)
    endif()
    # These diagnostics are authenticated product features, not fixture builds.
    option(VR_WITH_TRANSLATE_PROVIDER_TESTS "Enable authenticated translation diagnostics" ON)
    if(VR_WITH_TRANSLATE_PROVIDER_TESTS)
        target_compile_definitions(vr_http PRIVATE VR_WITH_TRANSLATE_PROVIDER_TESTS)
    endif()
    option(VR_WITH_EMBEDDING_PROVIDER_TESTS "Enable authenticated embedding diagnostics" ON)
    option(VR_WITH_KNOWLEDGE_WRITES "Enable authenticated knowledge writes" ON)
    if(VR_WITH_KNOWLEDGE_WRITES)
        target_sources(vr_services PRIVATE src/services/knowledge_http.c)
        target_compile_definitions(vr_http PRIVATE VR_WITH_KNOWLEDGE_WRITES)
        set_property(SOURCE src/services/subtitle_diagnostic_route.c APPEND PROPERTY COMPILE_DEFINITIONS VR_WITH_KNOWLEDGE_WRITES)
        set_property(SOURCE src/services/subtitle_knowledge_execution.c src/services/subtitle_knowledge_term.c
            src/services/subtitle_dictionary.c APPEND PROPERTY COMPILE_DEFINITIONS
            VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES=1 VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS=1
            VR_WITH_UNQUALIFIED_DICTIONARY_PROMOTION=1)
    endif()
    if(VR_WITH_EMBEDDING_PROVIDER_TESTS OR VR_WITH_TRANSLATE_PROVIDER_TESTS OR VR_WITH_KNOWLEDGE_WRITES)
        set_property(SOURCE src/services/subtitle_diagnostic_execution.c src/services/subtitle_remote_models.c
            APPEND PROPERTY COMPILE_DEFINITIONS VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS=1)
    endif()
    if(VR_WITH_EMBEDDING_PROVIDER_TESTS)
        target_compile_definitions(vr_http PRIVATE VR_WITH_EMBEDDING_PROVIDER_TESTS)
    endif()
    option(VR_WITH_ASR_PROVIDER_TESTS "Enable authenticated ASR diagnostic requests" ON)
    if(VR_WITH_ASR_PROVIDER_TESTS)
        pkg_check_modules(ASR_MEDIA REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil)
        target_sources(vr_services PRIVATE src/services/subtitle_asr_success.c)
        target_link_libraries(vr_services PRIVATE PkgConfig::ASR_MEDIA)
        set_property(SOURCE src/services/subtitle_asr_execution.c src/services/asr_diagnostic_media.c
            src/services/subtitle_remote_models.c APPEND PROPERTY COMPILE_DEFINITIONS
            VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS=1 VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS=1)
        target_compile_definitions(vr_http PRIVATE VR_WITH_ASR_PROVIDER_TESTS)
    endif()
    target_include_directories(vr_http PUBLIC include)
    if(VR_WITH_SAU_LOGIN_PROXY)
        set_property(SOURCE src/services/social_accounts.c APPEND PROPERTY COMPILE_DEFINITIONS VR_WITH_SAU_LOGIN_PROXY)
    endif()
    if(VR_WITH_SAU_CHECK_PROXY)
        target_compile_definitions(vr_http PRIVATE VR_WITH_SAU_CHECK_PROXY)
        set_property(SOURCE src/services/social_accounts.c APPEND PROPERTY COMPILE_DEFINITIONS VR_WITH_SAU_CHECK_PROXY)
    endif()
    # The shared LWS hides lws_parse. Resolve the HTTP server against its
    # matching archive first so the linker can observe request targets.
    include(CheckLinkerFlag)
    check_linker_flag(C "LINKER:--wrap=lws_parse" VR_LD_WRAP_LWS_PARSE)
    if(NOT VR_LD_WRAP_LWS_PARSE)
        message(FATAL_ERROR "HTTP raw path fidelity requires GNU ld compatible --wrap=lws_parse")
    endif()
    set(VR_LWS_ARCHIVE "${LIBWEBSOCKETS_LIBDIR}/libwebsockets.a")
    if(NOT LIBWEBSOCKETS_VERSION MATCHES "^4[.]3[.]5(-|$)" OR NOT EXISTS "${VR_LWS_ARCHIVE}")
        message(FATAL_ERROR "HTTP raw path fidelity requires libwebsockets 4.3.5 static archive (private parser ABI)")
    endif()
    find_package(ZLIB REQUIRED)
    # vr_external_deps can also reach executables before vr_http. Replace
    # the pkg-config library at its source, keeping non-HTTP fixtures intact.
    set_property(TARGET PkgConfig::LIBWEBSOCKETS PROPERTY INTERFACE_LINK_LIBRARIES
        "$<IF:$<IN_LIST:vr_http,$<TARGET_PROPERTY:LINK_LIBRARIES>>,${VR_LWS_ARCHIVE};OpenSSL::SSL;ZLIB::ZLIB;cap,${LIBWEBSOCKETS_LINK_LIBRARIES}>")
    target_link_options(vr_http INTERFACE "LINKER:--wrap=lws_parse")
    target_link_libraries(vr_http PUBLIC vr_contracts vr_app vr_auth vr_db vr_json vr_services vr_external_deps)
    target_compile_options(vr_http PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
    )
    target_compile_definitions(videoroll-c PRIVATE VR_HAVE_BACKEND_LIBRARIES)
    target_sources(vr_http PRIVATE src/app/download_worker.c src/app/background_worker.c)
    target_link_libraries(videoroll-c PRIVATE vr_http)
    add_executable(videoroll-c-terminal-release src/app/terminal_cleanup_release.c)
    target_link_libraries(videoroll-c-terminal-release PRIVATE vr_services vr_app)
    target_compile_options(videoroll-c-terminal-release PRIVATE -Wall -Wextra -Wpedantic)
    if(VR_WITH_ASR_PROVIDER_TESTS AND VR_WITH_EMBEDDING_PROVIDER_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(asr-offline EXCLUDE_FROM_ALL src/main.c tests/asr_mock_wire.c)
        target_compile_definitions(asr-offline PRIVATE VR_HAVE_BACKEND_LIBRARIES)
        target_link_libraries(asr-offline PRIVATE vr_http)
        target_link_options(asr-offline PRIVATE
            -Wl,--wrap=vr_subtitle_diagnostic_asr_post -Wl,--wrap=vr_subtitle_diagnostic_https_post)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(abandoned-upload-offline EXCLUDE_FROM_ALL tests/abandoned_upload_offline.c)
        target_link_libraries(abandoned-upload-offline PRIVATE vr_services)
        target_compile_options(abandoned-upload-offline PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        target_link_options(abandoned-upload-offline PRIVATE -Wl,--wrap=clock_gettime -Wl,--wrap=pselect
            -Wl,--wrap=flock -Wl,--wrap=unlinkat -Wl,--wrap=renameat)
        add_executable(youtube-home-offline EXCLUDE_FROM_ALL src/main.c tests/youtube_home_mock_feed.c)
        target_compile_definitions(youtube-home-offline PRIVATE VR_HAVE_BACKEND_LIBRARIES)
        target_link_libraries(youtube-home-offline PRIVATE vr_http)
        target_link_options(youtube-home-offline PRIVATE -Wl,--wrap=vr_youtube_home_feed_fetch)
        add_executable(workdir-cleanup-offline EXCLUDE_FROM_ALL src/main.c tests/workdir_cleanup_mock_unlink.c)
        target_compile_definitions(workdir-cleanup-offline PRIVATE VR_HAVE_BACKEND_LIBRARIES)
        target_link_libraries(workdir-cleanup-offline PRIVATE vr_http)
        target_link_options(workdir-cleanup-offline PRIVATE -Wl,--wrap=unlinkat -Wl,--wrap=fstatat -Wl,--wrap=renameat2)
    endif()
    # Dormant Cleanup stage source, not part of normal service or installation.
    add_library(vr_cleanup_stage_draft STATIC EXCLUDE_FROM_ALL src/services/cleanup_stage.c src/services/gc_receipt_retire_draft.c)
    target_link_libraries(vr_cleanup_stage_draft PUBLIC vr_services)
    target_compile_options(vr_cleanup_stage_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Dormant generic executor gateway source, never linked into normal app.
    add_library(vr_stage_gateway_draft STATIC EXCLUDE_FROM_ALL src/services/stage_gateway_draft.c)
    target_link_libraries(vr_stage_gateway_draft PUBLIC vr_services)
    target_compile_options(vr_stage_gateway_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Keep a standalone build target for the overview aggregation.
    add_library(vr_system_overview_draft STATIC EXCLUDE_FROM_ALL src/services/system_overview_draft.c)
    target_link_libraries(vr_system_overview_draft PRIVATE vr_services Threads::Threads)
    target_compile_options(vr_system_overview_draft PRIVATE $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>)
    # Same HTTP/auth/DB dispatch, private fixture providers replace only the
    # live runtime object at link time. Not built or installed by default.
    add_executable(vr_system_resource_http_fixture EXCLUDE_FROM_ALL src/main.c src/services/system_resource_runtime.c)
    target_compile_definitions(vr_system_resource_http_fixture PRIVATE VR_HAVE_BACKEND_LIBRARIES VR_RESOURCE_RUNTIME_FIXTURE VR_VERSION="${PROJECT_VERSION}")
    target_link_libraries(vr_system_resource_http_fixture PRIVATE vr_http vr_contracts vr_app vr_json vr_external_deps)

    # Feature options must compile their standalone targets in a plain build,
    # rather than merely declare EXCLUDE_FROM_ALL targets. Keep their existing
    # noninstallation/runtime isolation and leave unrelated fixtures opt-in.
    foreach(feature_target IN ITEMS
            vr_bili_observed_worker_draft vr_bili_wire_draft
            vr_sau_login_process_draft vr_sau_process_draft
            vr_bili_wire_bridge_draft vr_bili_subtitle_continuation_draft
            vr_bili_subtitle_wire_adapter_draft vr_bili_cover_subtitle_bridge_draft
            vr_sau_publish_lifecycle_draft vr_publish_all_prepare_draft
            vr_sau_observed_worker_draft vr_social_review_draft
            vr_dynamic_profile_publication_draft vr_publish_media_evidence_draft
            vr_locked_bilibili_direct_draft vr_locked_publication_recheck_draft
            vr_explicit_after_render_publication_draft vr_sau_receipt_attest_draft
            vr_sau_private_canonical_draft vr_sau_process_bridge_draft
            vr_sau_check_process_draft vr_sau_native_scheduler_draft
            vr_bili_p2_recovery_draft vr_bili_subtitle_manual_draft
            vr_bili_p2_subtitle_reopen_draft vr_bili_p2_worker_draft
            vr_bili_type_recommend_draft vr_h1_browser_read_draft
            vr_sau_login_draft vr_sau_account_write_draft
            vr_whisper_snapshot_draft vr_embedding_download_draft
            vr_remote_youtube_ingress_draft vr_cleanup_stage_draft
            vr_stage_gateway_draft vr_system_overview_draft)
        if(TARGET ${feature_target})
            set_target_properties(${feature_target} PROPERTIES EXCLUDE_FROM_ALL FALSE)
        endif()
    endforeach()
endif()
target_compile_options(videoroll-c PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wstrict-prototypes>
)

if(NOT VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK)
    install(TARGETS videoroll-c RUNTIME DESTINATION bin)
    if(TARGET videoroll-c-terminal-release)
        install(TARGETS videoroll-c-terminal-release RUNTIME DESTINATION bin)
    endif()
    if(TARGET videoroll-c-inference)
        install(TARGETS videoroll-c-inference RUNTIME DESTINATION bin)
        install(FILES ../../scripts/native/cuda_asr.py ../../scripts/native/gpu_cooperative.py
            DESTINATION bin/scripts/native)
    endif()
endif()
