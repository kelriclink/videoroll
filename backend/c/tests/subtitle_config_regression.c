/* Exercise the private write and freeze paths without a DB or model server. */
#include "subtitle_external_profile.c"
#include "subtitle_worker_translate.c"
#include "subtitle_providers.c"
#include "subtitle_worker_index.h"
#include "videoroll/translate_test.h"
#include <assert.h>

static unsigned requests;
bool __wrap_vr_subtitle_translation_chat(vr_subtitle_execution *s,const vr_model_provider *model,
    const char *operation,yyjson_mut_doc *payload,vr_model_result *result,vr_error *e){
    (void)s;(void)e;
    assert(!strcmp(operation,"index_translate")&&model->timeout_seconds==45);
    yyjson_mut_val *root=yyjson_mut_doc_get_root(payload);
    assert(yyjson_mut_get_uint(yyjson_mut_obj_get(root,"max_tokens"))==12000);
    yyjson_mut_val *messages=yyjson_mut_obj_get(root,"messages");
    yyjson_mut_val *system=yyjson_mut_obj_get(yyjson_mut_arr_get_first(messages),"content");
    assert(yyjson_mut_get_len(system)>10000);
    yyjson_doc *doc=yyjson_mut_val_imut_copy(messages,NULL);
    uint64_t tokens=0;
    assert(vr_translation_prompt_tokens(yyjson_doc_get_root(doc),&tokens,e));
    assert(tokens+12000+512<=32768);
    yyjson_doc_free(doc);
    *result=(vr_model_result){.envelope=json("{\"choices\":[{\"message\":{\"content\":\"{\\\"translations\\\":[{\\\"idx\\\":1,\\\"text\\\":\\\"ok\\\"}]}\"}}]}")};
    ++requests;
    return true;
}

static void check_settings(yyjson_val *settings,uint64_t seconds,uint64_t tokens,size_t chars,bool send){
    vr_error e={0};vr_subtitle_index p={0};
    char text[40001];memset(text,'x',sizeof(text)-1);text[sizeof(text)-1]=0;
    vr_asr_overlap_cue cues[]={{.text="Hello"},{.text=text}};
    assert(vr_subtitle_index_prepare(&p,settings,cues,2,&e));
    assert(p.provider.timeout_seconds==seconds&&p.provider.max_output_tokens==tokens&&p.context_chars==chars);
    vr_translate_test_input in={"Hi","zh","",2,2,0};vr_translate_test_plan plan={0};
    yyjson_doc *mode=json("{\"translate_provider\":\"index_translate\"}");
    assert(vr_translate_test_prepare(&in,settings,yyjson_doc_get_root(mode),NULL,NULL,&plan,&e));
    assert(plan.provider.timeout_seconds==seconds&&plan.provider.max_output_tokens==tokens);
    vr_translate_test_plan_clear(&plan);yyjson_doc_free(mode);
    if(send){
        vr_subtitle_execution execution={0};execution.profile.target="zh";
        vr_translation_rows rows={0};
        assert(vr_subtitle_index_batch(&execution,&p,cues,2,0,1,"",NULL,&rows,&e));
        assert(requests==1&&!strcmp(rows.rows[0].text,"ok"));vr_translation_rows_clear(&rows);
    }
    vr_subtitle_index_clear(&p);
}

static void index_settings(void){
    yyjson_doc *input=json("{\"timeout_seconds\":45,\"options\":{\"context_chars\":20000},\"models\":[{\"max_output_tokens\":12000}]}");
    yyjson_val *body=yyjson_doc_get_root(input);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,o);const char *detail=NULL;
    assert(patch_index(d,o,body,yyjson_arr_get_first(yyjson_obj_get(body,"models")),&detail));
    char *raw=yyjson_mut_write(d,0,NULL);yyjson_doc *saved=json(raw);
    assert(yyjson_is_uint(yyjson_obj_get(yyjson_doc_get_root(saved),"index_timeout_seconds")));
    check_settings(yyjson_doc_get_root(saved),45,12000,20000,true);
    yyjson_doc_free(input);yyjson_mut_doc_free(d);yyjson_doc_free(saved);free(raw);
    const char *legacy[]={"45.0","45.25","300.0","null","1","1e100"};
    unsigned expected[]={45,46,300,120,15,300};
    for(size_t i=0;i<sizeof(expected)/sizeof(*expected);++i){
        char buf[160];snprintf(buf,sizeof(buf),"{\"index_timeout_seconds\":%s,\"index_max_tokens\":16384,\"index_context_chars\":100000}",legacy[i]);
        saved=json(buf);check_settings(yyjson_doc_get_root(saved),expected[i],16384,100000,false);yyjson_doc_free(saved);
    }
}

static void freeze(const char *profile,const char *settings,unsigned retries){
    vr_model_provider model={.max_retries=3};vr_subtitle_execution s={0};
    s.profile.profile=json(profile);s.profile.translation_settings=json(settings);
    s.profile.provider=(vr_external_whisper){.engine="openvino",.model="large-v3",.language="auto"};
    assert(batch_budget(&s,&model,5).retries==retries);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=yyjson_mut_obj(d);
    assert(freeze_execution(d,root,&s.profile));
    yyjson_mut_val *snap=yyjson_mut_obj_get(root,"execution_v1");
    yyjson_doc_free(s.profile.profile);yyjson_doc_free(s.profile.translation_settings);
    s.profile.profile=yyjson_mut_val_imut_copy(yyjson_mut_obj_get(snap,"profile"),NULL);
    s.profile.translation_settings=yyjson_mut_val_imut_copy(yyjson_mut_obj_get(snap,"translation"),NULL);
    yyjson_mut_doc_free(d);
    assert(batch_budget(&s,&model,5).retries==retries);
    yyjson_doc_free(s.profile.profile);yyjson_doc_free(s.profile.translation_settings);
}

int main(void){
    unsetenv("VIDEOROLL_V2_INDEX_ENDPOINT");
    index_settings();
    freeze("{\"translate_max_retries\":0}","{\"default_max_retries\":1}",0);
    freeze("{}","{\"default_max_retries\":1}",1);
    freeze("{}","{\"default_max_retries\":0}",0);
    freeze("{}","{}",2); /* old snapshots: keep provider fallback, never read new live defaults */
    return 0;
}
