// Standalone feature probe, not part of the production worker.
// Input: mono 16 kHz native-endian float32 samples (normalized to [-1,1]).
#include <openvino/genai/whisper_pipeline.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

int main(int argc, char** argv) {
    try {
        if (argc != 5 && argc != 6) {
            std::cerr << "usage: probe MODEL DEVICE AUDIO_F32 WORD_TIMESTAMPS_0_OR_1 [CACHE_DIR]\n";
            return 2;
        }
        std::ifstream f(argv[3], std::ios::binary | std::ios::ate);
        auto n = f.tellg();
        if (!f || n <= 0 || n > 120 * 16000 * 4 || n % 4 != 0)
            throw std::runtime_error("expected 1-120 seconds of float32 PCM");
        std::vector<float> audio(static_cast<size_t>(n) / sizeof(float));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(audio.data()), n)) throw std::runtime_error("PCM read failed");
        if (std::any_of(audio.begin(), audio.end(), [](float x) { return !std::isfinite(x) || std::abs(x) > 1.01f; }))
            throw std::runtime_error("invalid PCM values");
        const std::string flag = argv[4];
        if (flag != "0" && flag != "1") throw std::runtime_error("word timestamps must be 0 or 1");
        const bool words = flag == "1";
        const auto t0 = std::chrono::steady_clock::now();
        ov::AnyMap properties{{"word_timestamps", words}};
        if (argc == 6) properties["CACHE_DIR"] = std::string(argv[5]);
        ov::genai::WhisperPipeline pipe(argv[1], argv[2], properties);
        const auto t1 = std::chrono::steady_clock::now();
        auto cfg = pipe.get_generation_config();
        cfg.return_timestamps = true;
        cfg.word_timestamps = words;
        cfg.num_beams = 1;
        cfg.max_new_tokens = 448;
        cfg.task = "transcribe";
        auto result = pipe.generate(audio, cfg);
        const auto t2 = std::chrono::steady_clock::now();
        const auto seconds = [](auto a, auto b) { return std::chrono::duration<double>(b-a).count(); };
        const auto duration = static_cast<double>(audio.size()) / 16000;
        size_t invalid = 0;
        if (result.words) for (const auto& w : *result.words) {
            if (!std::isfinite(w.start_ts) || !std::isfinite(w.end_ts) || w.start_ts < 0 || w.end_ts < w.start_ts || w.end_ts > duration + 0.05) ++invalid;
        }
        auto& m = result.perf_metrics.whisper_raw_metrics;
        const auto total_ms = [](const auto& durations) {
            double sum = 0.0;
            for (const auto& d : durations) sum += std::chrono::duration<double,std::milli>(d).count();
            return sum;
        };
        std::cout << "load_s=" << seconds(t0,t1) << " inference_s=" << seconds(t1,t2)
                  << " language=" << result.language << " segments=" << (result.chunks ? result.chunks->size() : 0)
                  << " words=" << (result.words ? result.words->size() : 0) << " invalid_words=" << invalid
                  << " encoder_calls=" << m.encode_inference_durations.size()
                  << " decoder_calls=" << m.decode_inference_durations.size()
                  << " alignment_calls=" << m.word_level_timestamps_processing_durations.size()
                  << " encoder_ms=" << total_ms(m.encode_inference_durations)
                  << " decoder_ms=" << total_ms(m.decode_inference_durations)
                  << " feature_ms=" << total_ms(m.features_extraction_durations)
                  << " alignment_ms=" << total_ms(m.word_level_timestamps_processing_durations) << '\n';
        return words && (!result.words || result.words->empty() || invalid) ? 3 : 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
