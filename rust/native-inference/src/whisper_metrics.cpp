// Stable narrow C ABI for the official C++ Whisper metrics unavailable in
// the GenAI 2026.4.1 C binding. Model generation remains upstream GenAI.
#include <openvino/genai/whisper_pipeline.hpp>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Pipeline=ov::genai::WhisperPipeline;
struct Result {
    ov::genai::WhisperDecodedResults decoded;
    std::string text;
    explicit Result(ov::genai::WhisperDecodedResults d)
      : decoded(std::move(d)),text(static_cast<std::string>(decoded)) {}
};
void set_error(char* buf,size_t cap,const char* msg) noexcept {
    if(buf && cap) std::snprintf(buf,cap,"%s",msg);
}
template<class F> void* protect(F&& f,char* err,size_t cap) noexcept {
    try {return f();}
    catch(const std::exception& e) {set_error(err,cap,e.what());}
    catch(...) {set_error(err,cap,"unknown OpenVINO exception");}
    return nullptr;
}
template<class D> double total_ms(const D& rows) {
    double total=0;
    for (const auto& d:rows) total+=std::chrono::duration<double,std::milli>(d).count();
    return total;
}
}
extern "C" {
uint32_t vr_whisper_abi() noexcept {return 1;}
void* vr_whisper_create(const char* model,const char* device,const char* cache,char* err,size_t cap) noexcept {
    return protect([&]() -> void* {
        if(!model||!device) throw std::invalid_argument("missing model/device");
        ov::AnyMap props;
        if(cache && *cache)props["CACHE_DIR"]=std::string(cache);
        return new Pipeline(model,device,props);
    },err,cap);
}
void vr_whisper_destroy(void* p) noexcept {delete static_cast<Pipeline*>(p);}
void* vr_whisper_generate(void* p,const float* audio,size_t n,const char* cfg_path,const char* language,char* err,size_t cap) noexcept {
    return protect([&]() -> void* {
        if(!p||!audio||!n||n>120*16000||!cfg_path)throw std::invalid_argument("invalid whisper request");
        ov::genai::WhisperGenerationConfig cfg{std::filesystem::path(cfg_path)};
        cfg.return_timestamps=true;
        cfg.task="transcribe";
        if(language && *language)cfg.language=std::string(language);
        auto decoded=static_cast<Pipeline*>(p)->generate(ov::genai::RawSpeechInput(audio,audio+n),cfg);
        return new Result(std::move(decoded));
    },err,cap);
}
void vr_whisper_result_destroy(void* p) noexcept {delete static_cast<Result*>(p);}
size_t vr_whisper_chunks(const void* p) noexcept {
    if(!p)return 0;
    const auto& c=static_cast<const Result*>(p)->decoded.chunks;
    return c?c->size():0;
}
int vr_whisper_chunk(const void* p,size_t i,float* start,float* end,const char** text) noexcept {
    if(!p||!start||!end||!text)return 0;
    const auto& c=static_cast<const Result*>(p)->decoded.chunks;
    if(!c||i>=c->size())return 0;
    const auto& row=(*c)[i];
    *start=row.start_ts;*end=row.end_ts;*text=row.text.c_str();
    return 1;
}
const char* vr_whisper_text(const void* p) noexcept {
    return p?static_cast<const Result*>(p)->text.c_str():nullptr;
}
int vr_whisper_metrics(const void* p,double* out,size_t n) noexcept {
    if(!p||!out||n!=8)return 0;
    const auto& m=static_cast<const Result*>(p)->decoded.perf_metrics.whisper_raw_metrics;
    out[0]=total_ms(m.features_extraction_durations);
    out[1]=total_ms(m.encode_inference_durations);
    out[2]=total_ms(m.decode_inference_durations);
    out[3]=total_ms(m.word_level_timestamps_processing_durations);
    out[4]=m.features_extraction_durations.size();
    out[5]=m.encode_inference_durations.size();
    out[6]=m.decode_inference_durations.size();
    out[7]=m.word_level_timestamps_processing_durations.size();
    return 1;
}
}
