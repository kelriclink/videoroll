/* YouDub provider and batch settings share the native control lock. */
typedef struct {bool auto_batch,idle_set;uint64_t size,idle;enum {SETTING_VOX,SETTING_MOSS,SETTING_INVALID} provider;} yd_setting_request;
static bool setting_field(vr_dubbing_setting_operation operation, unsigned index,
        yyjson_val *value, yd_setting_request *out) {
    if (operation == VR_DUBBING_SETTING_PROVIDER) {
        if (!yyjson_is_str(value)) return false;
        if (yyjson_equals_str(value, "voxcpm2")) out->provider = SETTING_VOX;
        else if (yyjson_equals_str(value, "moss-tts")) out->provider = SETTING_MOSS;
    } else if (index == 0U) {
        if (!yyjson_is_bool(value)) return false;
        out->auto_batch = yyjson_get_bool(value);
    } else if (index == 1U) {
        if (!yyjson_is_uint(value) || yyjson_get_uint(value) > SIZE_MAX) return false;
        out->size = yyjson_get_uint(value);
    } else if (!yyjson_is_null(value)) {
        if (!yyjson_is_uint(value)) return false;
        out->idle_set = true;
        out->idle = yyjson_get_uint(value);
    }
    return true;
}

static unsigned parse_setting(vr_dubbing_setting_operation operation, const char *data, size_t length,
        yd_setting_request *out) {
    static const char *const provider[] = {"provider"};
    static const char *const batch[] = {"tts_auto_batch", "tts_batch_size"};
    static const char *const moss[] = {"moss_auto_batch", "moss_batch_size", "moss_idle_seconds"};
    const char *const *names;
    unsigned required, count;
    *out = (yd_setting_request){.provider = SETTING_INVALID};
    switch (operation) {
        case VR_DUBBING_SETTING_PROVIDER: names = provider; required = count = 1U; break;
        case VR_DUBBING_SETTING_BATCH: names = batch; required = count = 2U; break;
        case VR_DUBBING_SETTING_MOSS_BATCH: names = moss; required = 2U; count = 3U; break;
        default: return 501U;
    }
    if (length > ENGINE_BODY_CAP) return 413U;
    if (!depth_ok(data, length)) return 400U;
    yyjson_doc *doc = yyjson_read(data, length, 0);
    if (!doc) return 400U;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok;
    if (yyjson_is_arr(root)) {
        /* serde's derived structs also accept positional JSON arrays. */
        size_t size = yyjson_arr_size(root);
        ok = size >= required;
        for (unsigned i = 0; ok && i < size && i < count; ++i)
            ok = setting_field(operation, i, yyjson_arr_get(root, i), out);
        if (ok && size > count) {
            yyjson_doc_free(doc);
            return 400U;
        }
    } else {
        yyjson_obj_iter iter;
        yyjson_val *key;
        unsigned seen = 0;
        ok = yyjson_obj_iter_init(root, &iter);
        while (ok && (key = yyjson_obj_iter_next(&iter)) != NULL) {
            unsigned i = 0;
            while (i < count && !yyjson_equals_str(key, names[i])) ++i;
            if (i == count) continue;
            unsigned bit = 1U << i;
            ok = !(seen & bit) && setting_field(operation, i, yyjson_obj_iter_get_val(key), out);
            seen |= bit;
        }
        unsigned mask = (1U << required) - 1U;
        ok = ok && (seen & mask) == mask;
    }
    yyjson_doc_free(doc);
    return ok ? 200U : 422U;
}
static unsigned setting_plain(char **response,bool *plain,unsigned status){
    *plain=true;const char *text=status==413U?"Failed to buffer the request body: length limit exceeded":
        status==400U?"Failed to parse the request body as JSON":"Failed to deserialize the JSON body into the target type";
    *response=strdup(text);return *response?status:500U;
}
static yd_persist setting_write(int dir,const char *runtime,int lock,const yd_control *old,
    vr_dubbing_setting_operation operation,const yd_setting_request *r,const atomic_bool *cancel){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return YD_UNWRITTEN;
    yyjson_val *original=yyjson_doc_get_root(old->value);
    yyjson_mut_val *root=yyjson_is_obj(original)?yyjson_val_mut_copy(d,original):yyjson_mut_obj(d);
    bool ok=root!=NULL;yd_persist result=YD_UNWRITTEN;
    if(ok&&operation==VR_DUBBING_SETTING_PROVIDER)
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_provider"),yyjson_mut_str(d,r->provider==SETTING_MOSS?"moss-tts":"voxcpm2"));
    else if(ok&&operation==VR_DUBBING_SETTING_BATCH)
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_auto_batch"),yyjson_mut_bool(d,r->auto_batch))&&
           yyjson_mut_obj_put(root,yyjson_mut_str(d,"tts_batch_size"),yyjson_mut_uint(d,r->size));
    else if(ok&&operation==VR_DUBBING_SETTING_MOSS_BATCH){
        ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_auto_batch"),yyjson_mut_bool(d,r->auto_batch))&&
           yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_batch_size"),yyjson_mut_uint(d,r->size));
        if(ok&&r->idle_set)ok=yyjson_mut_obj_put(root,yyjson_mut_str(d,"moss_idle_seconds"),yyjson_mut_uint(d,r->idle));
    }else ok=false;
    if(ok){yyjson_mut_doc_set_root(d,root);result=yd_persist_doc(dir,old,d,runtime,lock,cancel);}
    yyjson_mut_doc_free(d);return result;
}
static bool setting_paths(const vr_config *config,const char *runtime,yd_paths *p,char py[PATH_MAX],char vox[PATH_MAX]){
    p->runtime=runtime;
    p->python=config->youdub_python?config->youdub_python:getenv("VIDEOROLL_YOUDUB_PYTHON");
    if(!p->python){if(!yd_path(py,runtime,"venv/bin/python"))return false;p->python=py;}
    p->bridge=config->youdub_bridge?config->youdub_bridge:getenv("VIDEOROLL_V2_YOUDUB_BRIDGE");
    if (!p->bridge) p->bridge = access("scripts/native/youdub_bridge.py", F_OK) == 0 ?
        "scripts/native/youdub_bridge.py" : "../scripts/native/youdub_bridge.py";
    p->vox=getenv("VOXCPM_MODEL_DIR");
    if(!p->vox){if(!yd_path(vox,runtime,"models/OpenBMB__VoxCPM2-modelscope"))return false;p->vox=vox;}
    p->moss=getenv("MOSS_TTS_MODEL_DIR");if(!p->moss)p->moss="/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5";
    p->codec=getenv("MOSS_TTS_CODEC_DIR");if(!p->codec)p->codec="/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer";
    return true;
}
static unsigned validate_batch_setting(vr_dubbing_setting_operation operation,
    const yd_setting_request *request, char **response) {
    const yd_setting_request req=*request;
    /* Rust batch semantic ranges precede the backend selector. */
    if(operation==VR_DUBBING_SETTING_BATCH&&(req.size<1U||req.size>32U))
        return reply(response,400U,"invalid input: VoxCPM2 batch size must be 1–32");
    if(operation==VR_DUBBING_SETTING_MOSS_BATCH){
        if(req.size<1U||req.size>32U)return reply(response,400U,"invalid input: MOSS batch size must be 1–32");
        if(req.idle_set&&(req.idle<15U||req.idle>600U))return reply(response,400U,"invalid input: MOSS idle timeout must be 15–600 seconds");
    }
    return 200U;
}

static unsigned setting_switch_provider(const vr_config *config, vr_db_pool *db,
        const char *runtime, int dir, int control, const yd_control *old, const yd_setting_request *request,
        const atomic_bool *cancel, yd_persist *saved, char gpu_detail[YD_GPU_DETAIL_CAP], const char **detail) {
    yyjson_val *root = yyjson_doc_get_root(old->value);
    yyjson_val *value = yyjson_obj_get(root, "tts_provider");
    yd_provider target = request->provider == SETTING_MOSS ? YD_MOSS : YD_VOX;
    yd_provider previous = yyjson_equals_str(value, "moss-tts") ? YD_MOSS : YD_VOX;
    if (yyjson_is_str(value) ? yyjson_equals_str(value, yd_provider_name(target)) : target == YD_VOX) return 200U;
    bool resident = yyjson_is_true(yyjson_obj_get(root, "enabled")) && yyjson_is_true(yyjson_obj_get(root, "resident"));
    yd_paths paths = {0};
    char python[PATH_MAX], vox[PATH_MAX];
    if (!setting_paths(config, runtime, &paths, python, vox) || !yd_ready(&paths, target)) {
        *detail = target == YD_MOSS ? "conflict: moss-tts model/runtime is not installed" :
            "conflict: voxcpm2 model/runtime is not installed";
        return 409U;
    }
    /* Before stopping a service, establish that its old and new programs
     * are launchable from this installation. */
    char bridge[PATH_MAX];
    if (resident && (!realpath(paths.bridge, bridge) || !trusted_entry(bridge, false, false))) {
        *detail = "conflict: YouDub bridge is not available";
        return 409U;
    }
    int start = yd_lock(dir, YD_START_LOCK, cancel), pipeline = -1;
    if (start < 0) {
        *detail = "conflict: resident startup lock busy";
        return 409U;
    }
    bool stopped = false;
    yd_new_resident launched = {.pidfd = -1};
    vr_db_transaction *admission = NULL;
    unsigned result = yd_busy_guard(db, true, cancel, &admission);
    if (result != 200U) {
        *detail = result == 409U ? "conflict: queued/running dubbing jobs must finish before switching TTS provider" :
            "internal server error";
        goto done;
    }
    if (resident || !yd_resident_files_absent(dir)) {
        pipeline = yd_lock_for(dir, YD_PIPELINE_LOCK, 0, cancel);
        if (pipeline < 0) {
            result = 409U;
            *detail = "conflict: YouDub pipeline is busy";
            goto done;
        }
        if (!yd_control_same(dir, old) ||
                !yd_shutdown_resident(&paths, dir, control, start, pipeline, resident, cancel)) {
            result = 409U;
            *detail = "conflict: YouDub resident state must be resolved before switching TTS provider";
            goto done;
        }
        stopped = resident;
    }
    if (resident) {
        /* The bridge pins the new provider in its launch environment. Keep
         * the old document until the new process and receipts are accepted. */
        if (!yd_gpu_headroom(target, cancel, gpu_detail)) {
            result = 409U;
            *detail = gpu_detail;
            goto done;
        }
        result = yd_launch_resident(&paths, dir, control, start, pipeline, target, cancel, &launched, detail);
        if (result != 200U) goto done;
    }
    if (cancelled(cancel) || !same_runtime(runtime, dir) || !yd_named_lock(dir, control, YD_LOCK) ||
            !yd_named_lock(dir, start, YD_START_LOCK) || !yd_control_same(dir, old) ||
            (pipeline >= 0 && !yd_named_lock(dir, pipeline, YD_PIPELINE_LOCK)) ||
            (resident ? shutdown_wait(launched.pidfd, 0) != 0 : !yd_resident_files_absent(dir))) {
        result = 409U;
        *detail = "conflict: YouDub runtime changed before provider commit";
        goto done;
    }
    *saved = setting_write(dir, runtime, control, old, VR_DUBBING_SETTING_PROVIDER, request, cancel);
    result = *saved == YD_PERSISTED ? 200U : 500U;
    if (result != 200U) *detail = "internal server error";
done:
    if (stopped && *saved == YD_UNWRITTEN && yd_control_same(dir, old)) {
        /* Definite failure keeps the previous settings authoritative. Finish
         * a bounded restoration even if the caller has disconnected. */
        bool clean = launched.pidfd < 0 || yd_discard_launch(&paths, dir, control, start, pipeline, &launched);
        bool recovered = false;
        if (clean && yd_resident_files_absent(dir) && yd_ready(&paths, previous) &&
                yd_gpu_headroom(previous, NULL, NULL)) {
            yd_new_resident restored;
            const char *restore_detail;
            recovered = yd_launch_resident(&paths, dir, control, start, pipeline, previous, NULL,
                &restored, &restore_detail) == 200U;
            if (recovered) close(restored.pidfd);
        }
        if (!recovered) fputs("YouDub could not restore the previous provider after a failed change\n", stderr);
    }
    if (launched.pidfd >= 0) close(launched.pidfd);
    if (admission) vr_db_transaction_rollback(admission);
    if (pipeline >= 0) close(pipeline);
    close(start);
    return result;
}

unsigned int vr_dubbing_settings_update(const vr_config *config, vr_db_pool *db,
    vr_dubbing_setting_operation operation, const char *data, size_t length, const atomic_bool *cancel,
    char **response, bool *plain_error) {
    if (!config || !db || !response || *response || !plain_error) return 500U;
    *plain_error = false;
    yd_setting_request request;
    unsigned status = parse_setting(operation, data, length, &request);
    if (status != 200U) return setting_plain(response, plain_error, status);
    status = validate_batch_setting(operation, &request, response);
    if (status != 200U) return status;
    const char *backend = getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if (backend && !strcmp(backend, "index-echo")) {
        return reply(response, 400U, operation == VR_DUBBING_SETTING_PROVIDER ?
            "invalid input: YouDub TTS provider selection is unavailable while Index-Echo is selected" :
            operation == VR_DUBBING_SETTING_MOSS_BATCH ?
            "invalid input: MOSS batch settings require the YouDub backend" :
            "invalid input: batch settings require VoxCPM2");
    }
    if (operation == VR_DUBBING_SETTING_PROVIDER && request.provider == SETTING_INVALID)
        return reply(response, 400U, "invalid input: provider must be voxcpm2 or moss-tts");
    if (cancelled(cancel)) return reply(response, 503U, "service temporarily unavailable");

    const char *runtime = config->youdub_runtime ? config->youdub_runtime : getenv("VIDEOROLL_YOUDUB_RUNTIME");
    if (!runtime) runtime = "/DATA/youdub-runtime";
    int dir = trusted_dir(runtime, true);
    if (dir < 0) return reply(response, 409U, "conflict: YouDub runtime is not a trusted directory");
    int lock = yd_lock(dir, YD_LOCK, cancel);
    if (lock < 0) {
        close(dir);
        if (cancelled(cancel)) return reply(response, 503U, "service temporarily unavailable");
        return reply(response, 409U, "conflict: YouDub control lock busy or unqualified");
    }

    yd_control original = {0};
    yd_persist saved = YD_UNWRITTEN;
    unsigned result = 500U;
    const char *detail = "internal server error";
    char gpu_detail[YD_GPU_DETAIL_CAP];
    if (!yd_load(dir, &original)) goto done;
    if (operation == VR_DUBBING_SETTING_PROVIDER) {
        result = setting_switch_provider(config, db, runtime, dir, lock, &original, &request,
            cancel, &saved, gpu_detail, &detail);
        goto done;
    }
    saved = setting_write(dir, runtime, lock, &original, operation, &request, cancel);
    result = saved == YD_PERSISTED ? 200U : 500U;
done:
    yyjson_doc_free(original.value);
    int lock_closed = close(lock);
    int dir_closed = close(dir);
    if (saved == YD_COMMIT_UNCERTAIN || lock_closed != 0 || dir_closed != 0) {
        return reply(response, 500U, "internal server error");
    }
    if (cancelled(cancel)) return reply(response, 503U, "service temporarily unavailable");
    if (result != 200U) return reply(response, result, detail);
    return vr_dubbing_status(config, db, false, cancel, response);
}
