#define _GNU_SOURCE
#include "videoroll/config.h"
#include "videoroll/index_echo_status.h"
#include "videoroll/json.h"
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/system_resource_probe.h"
#include "subtitle_asr_paths.h"
#include "local_inference_transport.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void expect_root(const char *saved,const char *supplied,const char *expected) {
    char *root=NULL;
    assert(vr_subtitle_embedding_root_select(saved,saved?strlen(saved):0U,
        supplied,supplied?strlen(supplied):0U,&root)==200);
    assert(root&&!strcmp(root,expected));free(root);
}
int main(void) {
    assert(!unsetenv("VIDEOROLL_C_EMBEDDING_INFERENCE"));
    assert(!unsetenv("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE"));
    assert(!strcmp(vr_embedding_inference_path(),""));
    assert(!setenv("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE","/legacy/embedding",1));
    assert(!strcmp(vr_embedding_inference_path(),"/legacy/embedding"));
    assert(!setenv("VIDEOROLL_C_EMBEDDING_INFERENCE","/isolated/embedding",1));
    assert(!strcmp(vr_embedding_inference_path(),"/isolated/embedding"));
    assert(!setenv("VIDEOROLL_C_INFERENCE","/c/asr",1));
    assert(!strcmp(vr_asr_native_path(),"/c/asr"));
    assert(!strcmp(vr_embedding_inference_path(),"/isolated/embedding"));
    assert(!setenv("VIDEOROLL_C_EMBEDDING_INFERENCE","relative",1));
    assert(!strcmp(vr_embedding_inference_path(),""));
    assert(!setenv("VIDEOROLL_C_EMBEDDING_INFERENCE","",1));
    assert(!strcmp(vr_embedding_inference_path(),""));
    const char *blocked[]={"{\"kind\":\"asr\"}","{\"kind\":\"vad\"}","{\"kind\":\"devices\"}","{}","null","invalid",
        "{\"kind\":\"embedding\",\"kind\":\"asr\"}","{\"kind\":\"asr\",\"kind\":\"embedding\"}",
        "{\"kind\":\"embedding\",\"k\\u0069nd\":\"vad\"}","{\"kind\":\"embedding\\u0000asr\"}"};
    for(size_t i=0;i<sizeof(blocked)/sizeof(blocked[0]);++i){
        vr_json_document *reply=NULL;vr_json_value value=NULL;vr_error e={0};
        assert(vr_embedding_inference_request(blocked[i],strlen(blocked[i]),0,NULL,&reply,&value,&e)==VR_NATIVE_REPLY_FAILED);
        assert(!reply&&!value&&strstr(e.message,"embedding requests only"));
    }
    const char accepted[]="{\"kind\":\"embedding\"}";
    vr_json_document *reply=NULL;vr_json_value value=NULL;vr_error accepted_error={0};
    /* Valid embedding reaches the ordinary expired-deadline path, not the
     * kind guard; no executable or runtime is needed by this unit test. */
    assert(vr_embedding_inference_request(accepted,sizeof(accepted)-1U,0,NULL,&reply,&value,&accepted_error)==VR_NATIVE_REPLY_FAILED);
    assert(!reply&&!value&&!strstr(accepted_error.message,"embedding requests only"));
    assert(!unsetenv("VIDEOROLL_C_EMBEDDING_INFERENCE"));
    assert(!unsetenv("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE"));
    assert(!unsetenv("VIDEOROLL_C_INFERENCE"));
    const char *custom="/configured models/with \"quotes\"";
    assert(!setenv("EMBEDDING_MODEL_ROOT",custom,1));
    expect_root(NULL,NULL,custom);
    expect_root("   ",NULL,custom);
    expect_root("/saved",NULL,"/saved");
    expect_root("/saved","/requested","/requested");
    vr_error error={0};char *json=NULL;
    assert(vr_subtitle_translate_base_view_json("{}",2U,&json,&error));
    vr_json_document *doc=NULL;const char *path=NULL;size_t n=0U;
    assert(vr_json_parse(json,strlen(json),65536U,&doc,&error));
    assert(vr_json_object_string(doc,"rag_embedding_model_dir",&path,&n));
    assert(n==strlen(custom)&&!memcmp(path,custom,n));
    free(json);vr_json_document_free(doc);json=NULL;doc=NULL;
    const char saved[]="{\"rag_embedding_model_dir\":\"/saved\"}";
    assert(vr_subtitle_translate_base_view_json(saved,strlen(saved),&json,&error));
    assert(vr_json_parse(json,strlen(json),65536U,&doc,&error));
    assert(vr_json_object_string(doc,"rag_embedding_model_dir",&path,&n));
    assert(n==6U&&!memcmp(path,"/saved",n));
    free(json);vr_json_document_free(doc);
    assert(!setenv("EMBEDDING_MODEL_ROOT","",1));expect_root(NULL,NULL,"/models/embeddings");
    assert(!unsetenv("EMBEDDING_MODEL_ROOT"));expect_root(NULL,NULL,"/models/embeddings");

    char directory[]="/tmp/vr-config-paths-XXXXXX",program[256];
    assert(mkdtemp(directory));
    assert(snprintf(program,sizeof(program),"%s/systemctl",directory)>0);
    FILE *file=fopen(program,"w");assert(file);
    assert(fputs("#!/bin/sh\nprintf '%s\\n' \"$2\"\n",file)>=0);
    assert(!fclose(file)&&!chmod(program,0700));
    assert(!setenv("SYSTEMCTL_PATH",program,1));
    assert(!setenv("WORKER_SERVICE_UNIT","configured-worker.service",1));
    char *state=vr_worker_unit_state(false,NULL);
    assert(state&&!strcmp(state,"configured-worker.service"));free(state);
    assert(!setenv("WORKER_ALTERNATE_SERVICE_UNIT","alternate-worker.service",1));
    state=vr_worker_unit_state(true,NULL);
    assert(state&&!strcmp(state,"alternate-worker.service"));free(state);
    /* Configured absolute probes accept writable ancestors/executables while
     * retaining regular-file, execution-bit and absolute-path checks. */
    assert(!setenv("DF_PATH",program,1));
    char *output=NULL;size_t length=0U;
    assert(!chmod(directory,0777)&&!chmod(program,0777));
    assert(vr_resource_probe_live_run(VR_PROBE_DF,"/",NULL,&output,&length)==VR_PROBE_OK);
    assert(output&&length==3U&&!memcmp(output,"--\n",3U));free(output);output=NULL;length=0U;
    assert(!chmod(program,0600));
    assert(vr_resource_probe_live_run(VR_PROBE_DF,"/",NULL,&output,&length)==VR_PROBE_UNAVAILABLE);
    assert(!output&&!length);
    assert(!setenv("NVIDIA_SMI_PATH","relative/nvidia-smi",1));
    assert(vr_resource_probe_live_run(VR_PROBE_NVIDIA_GPU,NULL,NULL,&output,&length)==VR_PROBE_UNAVAILABLE);
    assert(!output&&!length);
    assert(!unlink(program)&&!rmdir(directory));
    puts("PASS embedding adapter separation/kind guard, defaults/precedence/JSON, configured argv and relaxed probe purity with functional checks");
    return 0;
}
