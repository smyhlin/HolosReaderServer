#include "frontend.hpp"
#include "holos/gateway.hpp"
#include "holos/ort_cpu.hpp"
#include "holos/profile_registry.hpp"
#include "holos/speech.hpp"
#include "holos/supertonic.hpp"
#include "holos/voice_encoder.hpp"
#ifdef HOLOS_CONTEXTUAL_STRESS
#include "holos/contextual_stress.hpp"
#endif

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string sha256_bytes_hex(const void* data, std::size_t size) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx.get(), data, size) != 1) {
        throw std::runtime_error("sha256_failed");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &len) != 1) {
        throw std::runtime_error("sha256_failed");
    }
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < len; ++i) {
        oss << std::setw(2) << static_cast<unsigned int>(digest[i]);
    }
    return oss.str();
}

std::string sha256_file_hex(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("failed_to_read_file: " + path.string());
    std::string buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return sha256_bytes_hex(buf.data(), buf.size());
}

long peak_rss_kb() {
    rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) return ru.ru_maxrss;
    return -1;
}

void write_wav_pcm16_mono(const std::filesystem::path& path,
                          const std::vector<std::int16_t>& samples,
                          std::uint32_t sample_rate) {
    const std::uint32_t data_bytes = static_cast<std::uint32_t>(samples.size() * 2);
    const std::uint32_t riff_size = 36u + data_bytes;
    const std::uint16_t audio_fmt = 1;
    const std::uint16_t channels = 1;
    const std::uint32_t byte_rate = sample_rate * 2;
    const std::uint16_t block_align = 2;
    const std::uint16_t bits_per_sample = 16;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("failed_to_open_wav: " + path.string());
    auto w16 = [&](std::uint16_t v) {
        char b[2] = {static_cast<char>(v & 0xff), static_cast<char>((v >> 8) & 0xff)};
        out.write(b, 2);
    };
    auto w32 = [&](std::uint32_t v) {
        char b[4] = {
            static_cast<char>(v & 0xff),
            static_cast<char>((v >> 8) & 0xff),
            static_cast<char>((v >> 16) & 0xff),
            static_cast<char>((v >> 24) & 0xff),
        };
        out.write(b, 4);
    };
    out.write("RIFF", 4);
    w32(riff_size);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    w32(16);
    w16(audio_fmt);
    w16(channels);
    w32(sample_rate);
    w32(byte_rate);
    w16(block_align);
    w16(bits_per_sample);
    out.write("data", 4);
    w32(data_bytes);
    for (std::int16_t s : samples) {
        w16(static_cast<std::uint16_t>(s));
    }
    out.flush();
    if (!out) throw std::runtime_error("failed_to_write_wav: " + path.string());
}

struct AudioStats {
    double rms_dbfs = -120.0;
    double peak_dbfs = -120.0;
    double duration_ms = 0.0;
};

AudioStats compute_audio_stats(const std::vector<std::int16_t>& samples, std::uint32_t sample_rate) {
    AudioStats st;
    if (samples.empty() || sample_rate == 0) return st;
    double sum_sq = 0.0;
    double peak = 0.0;
    for (std::int16_t s : samples) {
        const double x = static_cast<double>(s) / 32768.0;
        sum_sq += x * x;
        peak = std::max(peak, std::abs(x));
    }
    const double rms = std::sqrt(sum_sq / static_cast<double>(samples.size()));
    st.rms_dbfs = rms > 1e-12 ? 20.0 * std::log10(rms) : -120.0;
    st.peak_dbfs = peak > 1e-12 ? 20.0 * std::log10(peak) : -120.0;
    st.duration_ms = 1000.0 * static_cast<double>(samples.size()) / static_cast<double>(sample_rate);
    return st;
}

nlohmann::json analyze_text_pair(std::string_view raw_text, std::string_view prepared_text) {
    const auto raw_spelled = holos::frontend::spell_literal_digits(raw_text);
    const auto raw_spans = holos::frontend::plan_speech_spans(raw_spelled, 100, false);
    const auto prep_spans = holos::frontend::plan_speech_spans(prepared_text, 180, true);

    auto encode_spans = [](const std::vector<holos::frontend::SpeechSpan>& spans) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& s : spans) {
            arr.push_back({
                {"text", s.text},
                {"ipa", holos::frontend::ipa(s.text)},
                {"utf16_start", s.utf16_start},
                {"utf16_end", s.utf16_end},
            });
        }
        return arr;
    };

    return {
        {"raw", {
            {"input", raw_text},
            {"input_sha256", sha256_bytes_hex(raw_text.data(), raw_text.size())},
            {"has_literal_digits", holos::frontend::has_literal_digits(raw_text)},
            {"contains_ukrainian", holos::frontend::contains_ukrainian(raw_text)},
            {"spelled_literal_digits", raw_spelled},
            {"ipa", holos::frontend::ipa(raw_spelled)},
            {"span_count", raw_spans.size()},
            {"spans", encode_spans(raw_spans)},
        }},
        {"prepared", {
            {"input", prepared_text},
            {"input_sha256", sha256_bytes_hex(prepared_text.data(), prepared_text.size())},
            {"has_literal_digits", holos::frontend::has_literal_digits(prepared_text)},
            {"contains_ukrainian", holos::frontend::contains_ukrainian(prepared_text)},
            {"ipa", holos::frontend::ipa(prepared_text)},
            {"span_count", prep_spans.size()},
            {"spans", encode_spans(prep_spans)},
        }},
    };
}

int cmd_frontend_corpus(const std::filesystem::path& corpus_path) {
    std::ifstream in(corpus_path);
    if (!in) throw std::runtime_error("cannot_open_corpus: " + corpus_path.string());
    nlohmann::json corpus;
    in >> corpus;

    nlohmann::json out = {
        {"schemaVersion", corpus.value("schemaVersion", "")},
        {"preparedTextMode", corpus.value("preparedTextMode", "")},
        {"preparationRevision", corpus.value("preparationRevision", "")},
        {"corpus_sha256", sha256_file_hex(corpus_path)},
        {"normalizationCases", nlohmann::json::array()},
        {"stressAndOverrideCases", nlohmann::json::array()},
        {"passageContextCases", nlohmann::json::array()},
        {"expectedUnsupportedCases", nlohmann::json::array()},
    };

    if (corpus.contains("normalizationCases")) {
        for (const auto& c : corpus.at("normalizationCases")) {
            const std::string raw = c.at("input").get<std::string>();
            const std::string prep = c.at("expectedPrepared").get<std::string>();
            auto analysis = analyze_text_pair(raw, prep);
            const std::string expected_ipa = c.value("expectedIpa", "");
            analysis["id"] = c.at("id");
            analysis["category"] = c.at("category");
            analysis["expected_ipa"] = expected_ipa;
            analysis["prepared_ipa_matches_expected"] =
                expected_ipa.empty() ? true : (analysis["prepared"]["ipa"].get<std::string>() == expected_ipa);
            out["normalizationCases"].push_back(std::move(analysis));
        }
    }
    if (corpus.contains("stressAndOverrideCases")) {
        for (const auto& c : corpus.at("stressAndOverrideCases")) {
            const std::string raw = c.at("input").get<std::string>();
            const std::string prep = c.value("expectedPreparedWithStress", raw);
            auto analysis = analyze_text_pair(raw, prep);
            const std::string expected_ipa = c.value("expectedIpa", "");
            analysis["id"] = c.at("id");
            analysis["category"] = c.at("category");
            analysis["expected_ipa"] = expected_ipa;
            analysis["prepared_ipa_matches_expected"] =
                expected_ipa.empty() ? true : (analysis["prepared"]["ipa"].get<std::string>() == expected_ipa);
            out["stressAndOverrideCases"].push_back(std::move(analysis));
        }
    }
    if (corpus.contains("passageContextCases")) {
        for (const auto& c : corpus.at("passageContextCases")) {
            const std::string raw = c.at("input").get<std::string>();
            auto analysis = analyze_text_pair(raw, raw);
            analysis["id"] = c.at("id");
            analysis["category"] = c.at("category");
            out["passageContextCases"].push_back(std::move(analysis));
        }
    }
    if (corpus.contains("expectedUnsupportedCases")) {
        for (const auto& c : corpus.at("expectedUnsupportedCases")) {
            const std::string raw = c.at("input").get<std::string>();
            const std::string cur = c.value("currentBehavior", raw);
            auto analysis = analyze_text_pair(raw, cur);
            analysis["id"] = c.at("id");
            analysis["category"] = c.at("category");
            analysis["status"] = c.value("status", "");
            analysis["desiredFutureBehavior"] = c.value("desiredFutureBehavior", "");
            out["expectedUnsupportedCases"].push_back(std::move(analysis));
        }
    }
    std::cout << out.dump(2) << "\n";
    return 0;
}

struct CollectedAudio {
    bool got_first = false;
    double first_pcm_ms = -1.0;
    std::vector<std::int16_t> samples;
};

std::vector<float> load_f32le_256(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot_open_embedding: " + path.string());
    std::array<unsigned char, 1024> raw{};
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    if (in.gcount() != 1024) throw std::runtime_error("embedding_must_be_1024_bytes");
    std::vector<float> out(256);
    for (std::size_t i = 0; i < 256; ++i) {
        std::uint32_t bits =
            static_cast<std::uint32_t>(raw[i * 4]) |
            (static_cast<std::uint32_t>(raw[i * 4 + 1]) << 8) |
            (static_cast<std::uint32_t>(raw[i * 4 + 2]) << 16) |
            (static_cast<std::uint32_t>(raw[i * 4 + 3]) << 24);
        out[i] = std::bit_cast<float>(bits);
    }
    return out;
}

int cmd_render_holos(int argc, char** argv) {
    if (argc < 6) {
        throw std::runtime_error(
            "usage: --render-holos <assets_dir> <ort_lib> <text> <out_wav> "
            "[--prepared] [--int8] [--preset N] [--embedding-f32le path] [--l2-normalize] [--threads N]");
    }
    const std::filesystem::path assets = argv[2];
    const std::filesystem::path ort_lib = argv[3];
    const std::string text = argv[4];
    const std::filesystem::path out_wav = argv[5];

    bool prepared = false;
    bool int8 = false;
    int preset_id = 84;
    std::filesystem::path embedding_path;
    bool l2_normalize = false;
    unsigned threads = 4;

    for (int i = 6; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--prepared") prepared = true;
        else if (arg == "--int8") int8 = true;
        else if (arg == "--l2-normalize") l2_normalize = true;
        else if (arg == "--preset" && i + 1 < argc) preset_id = std::stoi(argv[++i]);
        else if (arg == "--embedding-f32le" && i + 1 < argc) embedding_path = argv[++i];
        else if (arg == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(std::stoul(argv[++i]));
        else throw std::runtime_error("unknown_arg: " + arg);
    }

    const bool load_all = embedding_path.empty() && preset_id != 84 && preset_id != 43;
    const bool load_adaptive = embedding_path.empty() && preset_id == 43;
    auto t_load0 = Clock::now();
    auto runtime = holos::open_ort_cpu(assets, ort_lib, threads, int8);
    holos::SpeechModel model(assets, std::move(runtime), false, false, load_adaptive, load_all, int8);
    const double load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_load0).count();

    std::unique_ptr<holos::SpeakerEmbedding> custom_emb;
    double raw_norm = 0.0;
    double used_norm = 0.0;
    std::string embedding_mode = "factory_preset";

    if (!embedding_path.empty()) {
        auto vec = load_f32le_256(embedding_path);
        double sum_sq = 0.0;
        for (float v : vec) sum_sq += static_cast<double>(v) * v;
        raw_norm = std::sqrt(sum_sq);
        if (l2_normalize) {
            for (float& v : vec) v = static_cast<float>(v / raw_norm);
            used_norm = 1.0;
            embedding_mode = "l2_normalized";
            custom_emb = std::make_unique<holos::SpeakerEmbedding>(vec);
        } else {
            used_norm = raw_norm;
            embedding_mode = "preserved_magnitude";
            custom_emb = std::make_unique<holos::SpeakerEmbedding>(
                holos::SpeakerEmbedding::from_preset_vector(vec));
        }
    }

    std::vector<std::int16_t> samples;
    auto t0 = Clock::now();
    bool got_first = false;
    double first_pcm_ms = -1.0;
    model.render(
        text,
        1.0f,
        [] { return false; },
        [&](std::span<const std::int16_t> pcm) {
            if (!got_first && !pcm.empty()) {
                got_first = true;
                first_pcm_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            }
            samples.insert(samples.end(), pcm.begin(), pcm.end());
            return true;
        },
        prepared,
        static_cast<holos::HolosPreset>(preset_id),
        custom_emb.get());
    const double total_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    if (out_wav.has_parent_path()) std::filesystem::create_directories(out_wav.parent_path());
    write_wav_pcm16_mono(out_wav, samples, 24000);
    const auto stats = compute_audio_stats(samples, 24000);

    nlohmann::json result = {
        {"engine", int8 ? "holos-int8" : "holos-fp32"},
        {"quantization", int8 ? "int8_u8s8" : "fp32"},
        {"preprocessing_mode", prepared ? "reader-prepared-v1" : "raw"},
        {"preset_id", preset_id},
        {"embedding_mode", embedding_mode},
        {"embedding_raw_l2_norm", raw_norm},
        {"embedding_used_l2_norm", used_norm},
        {"sample_rate", 24000},
        {"channels", 1},
        {"bits_per_sample", 16},
        {"sample_count", samples.size()},
        {"duration_ms", stats.duration_ms},
        {"rms_dbfs", stats.rms_dbfs},
        {"peak_dbfs", stats.peak_dbfs},
        {"load_ms", load_ms},
        {"first_pcm_ms", first_pcm_ms},
        {"total_ms", total_ms},
        {"peak_rss_kb", peak_rss_kb()},
        {"input_sha256", sha256_bytes_hex(text.data(), text.size())},
        {"wav_path", out_wav.string()},
        {"wav_sha256", sha256_file_hex(out_wav)},
    };
    std::cout << result.dump(2) << "\n";
    return 0;
}

int cmd_render_supertonic(int argc, char** argv) {
    if (argc < 7) {
        throw std::runtime_error(
            "usage: --render-supertonic <assets_dir> <ort_lib> <voice> <text> <out_wav> [--prepared] [--threads N]");
    }
    const std::filesystem::path assets = argv[2];
    const std::filesystem::path ort_lib = argv[3];
    const std::string voice = argv[4];
    const std::string text = argv[5];
    const std::filesystem::path out_wav = argv[6];

    bool prepared = false;
    unsigned threads = 4;
    for (int i = 7; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--prepared") prepared = true;
        else if (arg == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(std::stoul(argv[++i]));
        else throw std::runtime_error("unknown_arg: " + arg);
    }

    auto t_load0 = Clock::now();
    auto engine = holos::open_supertonic(assets, ort_lib, threads, voice);
    const double load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_load0).count();

    auto t0 = Clock::now();
    CollectedAudio collected;
    holos::PcmSink sink(
        [] { return false; },
        [&](std::span<const std::int16_t> pcm) {
            if (!collected.got_first && !pcm.empty()) {
                collected.got_first = true;
                collected.first_pcm_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            }
            collected.samples.insert(collected.samples.end(), pcm.begin(), pcm.end());
            return true;
        });
    const auto status = prepared
        ? engine->synthesize_prepared(text, 1.0f, sink)
        : engine->synthesize(text, 1.0f, sink);
    const double total_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (status != holos::EngineResult::completed) {
        throw std::runtime_error("supertonic_synthesis_incomplete");
    }

    const std::uint32_t rate = static_cast<std::uint32_t>(engine->rate());
    if (out_wav.has_parent_path()) std::filesystem::create_directories(out_wav.parent_path());
    write_wav_pcm16_mono(out_wav, collected.samples, rate);
    const auto stats = compute_audio_stats(collected.samples, rate);

    nlohmann::json result = {
        {"engine", "supertonic-3"},
        {"quantization", "fp32_onnx"},
        {"backend", std::string(engine->backend())},
        {"recipe", std::string(engine->recipe())},
        {"voice", voice},
        {"preprocessing_mode", prepared ? "reader-prepared-v1" : "raw"},
        {"sample_rate", rate},
        {"channels", 1},
        {"bits_per_sample", 16},
        {"sample_count", collected.samples.size()},
        {"duration_ms", stats.duration_ms},
        {"rms_dbfs", stats.rms_dbfs},
        {"peak_dbfs", stats.peak_dbfs},
        {"load_ms", load_ms},
        {"first_pcm_ms", collected.first_pcm_ms},
        {"total_ms", total_ms},
        {"peak_rss_kb", peak_rss_kb()},
        {"input_sha256", sha256_bytes_hex(text.data(), text.size())},
        {"wav_path", out_wav.string()},
        {"wav_sha256", sha256_file_hex(out_wav)},
    };
    std::cout << result.dump(2) << "\n";
    return 0;
}

int cmd_contextual_stress(int argc, char** argv) {
#ifdef HOLOS_CONTEXTUAL_STRESS
    if (argc < 5) {
        throw std::runtime_error("usage: --contextual-stress <manifest.json> <ort_lib> <request.json>");
    }
    const std::filesystem::path manifest = argv[2];
    const std::filesystem::path ort_lib = argv[3];
    const std::filesystem::path req_path = argv[4];
    std::ifstream in(req_path);
    if (!in) throw std::runtime_error("cannot_open_request: " + req_path.string());
    std::string req_body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto t_load0 = Clock::now();
    holos::ContextualStress cs(manifest, ort_lib);
    const double load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_load0).count();

    auto t0 = Clock::now();
    const std::string resp_body = cs.resolve(req_body, [] { return false; });
    const double resolve_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    nlohmann::json result = {
        {"profile", std::string(holos::contextual_profile)},
        {"recipe", std::string(cs.recipe())},
        {"load_ms", load_ms},
        {"resolve_ms", resolve_ms},
        {"peak_rss_kb", peak_rss_kb()},
        {"response", nlohmann::json::parse(resp_body)},
    };
    std::cout << result.dump(2) << "\n";
    return 0;
#else
    (void)argc;
    (void)argv;
    nlohmann::json result = {
        {"error", "contextual_stress_not_compiled"},
    };
    std::cout << result.dump(2) << "\n";
    return 2;
#endif
}

}  // namespace

double percentile_us(std::vector<double> values, double pct) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const std::size_t idx = static_cast<std::size_t>((pct / 100.0) * static_cast<double>(values.size() - 1));
    return values[std::min(idx, values.size() - 1)];
}

int cmd_verbalization_bench(const std::filesystem::path& corpus_path, int warm_iters) {
    std::ifstream in(corpus_path);
    if (!in) throw std::runtime_error("cannot_open_corpus: " + corpus_path.string());
    const auto corpus = nlohmann::json::parse(in);
    const auto& cases = corpus.at("cases");

    constexpr std::size_t span_limit = 250;
    std::vector<double> raw_cold_us;
    std::vector<double> raw_warm_all_us;
    std::vector<double> prep_cold_us;
    std::vector<double> prep_warm_all_us;

    nlohmann::json results = nlohmann::json::array();
    int clean_controls_total = 0;
    int clean_controls_drifted = 0;
    int raw_digits_remaining = 0;
    int raw_idempotent_count = 0;

    for (const auto& c : cases) {
        const std::string id = c.at("id").get<std::string>();
        const std::string lang = c.at("language").get<std::string>();
        const std::string cat = c.at("category").get<std::string>();
        const std::string raw = c.at("rawInput").get<std::string>();
        const std::string prepared = c.at("readerRoutedOutput").get<std::string>();
        const bool clean_ctrl = c.value("cleanControl", false);

        auto t0 = Clock::now();
        const std::string raw_spelled = holos::frontend::spell_literal_digits(raw);
        const std::string raw_ipa = (lang == "uk") ? holos::frontend::ipa(raw_spelled) : std::string{};
        const auto raw_spans = holos::frontend::plan_speech_spans(raw, span_limit, false);
        const double raw_c_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
        raw_cold_us.push_back(raw_c_us);

        const bool idempotent = (holos::frontend::spell_literal_digits(raw_spelled) == raw_spelled);
        if (idempotent) ++raw_idempotent_count;
        const bool has_digits_after = holos::frontend::has_literal_digits(raw_spelled);
        if (has_digits_after) ++raw_digits_remaining;
        if (clean_ctrl) {
            ++clean_controls_total;
            if (raw_spelled != raw) ++clean_controls_drifted;
        }

        auto tp0 = Clock::now();
        const std::string prep_ipa = (lang == "uk") ? holos::frontend::ipa(prepared) : std::string{};
        const auto prep_spans = holos::frontend::plan_speech_spans(prepared, span_limit, true);
        const double prep_c_us = std::chrono::duration<double, std::micro>(Clock::now() - tp0).count();
        prep_cold_us.push_back(prep_c_us);

        std::vector<double> case_raw_warm;
        std::vector<double> case_prep_warm;
        case_raw_warm.reserve(static_cast<std::size_t>(warm_iters));
        case_prep_warm.reserve(static_cast<std::size_t>(warm_iters));
        for (int iter = 0; iter < warm_iters; ++iter) {
            auto tw0 = Clock::now();
            auto s = holos::frontend::spell_literal_digits(raw);
            if (lang == "uk") (void)holos::frontend::ipa(s);
            (void)holos::frontend::plan_speech_spans(raw, span_limit, false);
            const double w_us = std::chrono::duration<double, std::micro>(Clock::now() - tw0).count();
            case_raw_warm.push_back(w_us);
            raw_warm_all_us.push_back(w_us);

            auto tpw0 = Clock::now();
            if (lang == "uk") (void)holos::frontend::ipa(prepared);
            (void)holos::frontend::plan_speech_spans(prepared, span_limit, true);
            const double pw_us = std::chrono::duration<double, std::micro>(Clock::now() - tpw0).count();
            case_prep_warm.push_back(pw_us);
            prep_warm_all_us.push_back(pw_us);
        }

        results.push_back(nlohmann::json{
            {"id", id},
            {"language", lang},
            {"category", cat},
            {"clean_control", clean_ctrl},
            {"raw_spelled_fallback", raw_spelled},
            {"raw_spelled_idempotent", idempotent},
            {"raw_digits_remaining", has_digits_after},
            {"raw_span_count", raw_spans.size()},
            {"prepared_span_count", prep_spans.size()},
            {"raw_ipa", raw_ipa},
            {"prepared_ipa", prep_ipa},
            {"raw_cold_us", raw_c_us},
            {"raw_warm_p50_us", percentile_us(case_raw_warm, 50.0)},
            {"raw_warm_p95_us", percentile_us(case_raw_warm, 95.0)},
            {"prepared_cold_us", prep_c_us},
            {"prepared_warm_p50_us", percentile_us(case_prep_warm, 50.0)},
            {"prepared_warm_p95_us", percentile_us(case_prep_warm, 95.0)},
        });
    }

    const auto mem = holos::read_process_memory();
    nlohmann::json out = {
        {"schemaVersion", corpus.value("schemaVersion", "verbalization-benchmark-v1")},
        {"case_count", cases.size()},
        {"warm_iters", warm_iters},
        {"server_raw_fallback", {
            {"cold_first_call_us", raw_cold_us.empty() ? 0.0 : raw_cold_us.front()},
            {"cold_p50_us", percentile_us(raw_cold_us, 50.0)},
            {"cold_p95_us", percentile_us(raw_cold_us, 95.0)},
            {"warm_p50_us", percentile_us(raw_warm_all_us, 50.0)},
            {"warm_p95_us", percentile_us(raw_warm_all_us, 95.0)},
            {"digits_remaining_count", raw_digits_remaining},
            {"idempotent_count", raw_idempotent_count},
            {"clean_controls_total", clean_controls_total},
            {"clean_controls_drifted", clean_controls_drifted},
        }},
        {"server_prepared_frontend", {
            {"cold_first_call_us", prep_cold_us.empty() ? 0.0 : prep_cold_us.front()},
            {"cold_p50_us", percentile_us(prep_cold_us, 50.0)},
            {"cold_p95_us", percentile_us(prep_cold_us, 95.0)},
            {"warm_p50_us", percentile_us(prep_warm_all_us, 50.0)},
            {"warm_p95_us", percentile_us(prep_warm_all_us, 95.0)},
        }},
        {"memory", {
            {"rss_bytes", mem.rss_bytes},
            {"peak_rss_bytes", mem.peak_rss_bytes},
            {"peak_rss_kb", peak_rss_kb()},
        }},
        {"cases", std::move(results)},
    };
    std::cout << out.dump(2) << "\n";
    return 0;
}

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            std::cerr << "usage: holos_pronunciation_probe [--frontend-corpus|--verbalization-bench|--render-holos|--render-supertonic|--contextual-stress] ...\n";
            return 2;
        }
        const std::string mode = argv[1];
        if (mode == "--frontend-corpus") {
            if (argc != 3) throw std::runtime_error("usage: --frontend-corpus <corpus.json>");
            return cmd_frontend_corpus(argv[2]);
        }
        if (mode == "--verbalization-bench") {
            if (argc < 3 || argc > 4) throw std::runtime_error("usage: --verbalization-bench <corpus.json> [warm_iters]");
            const int iters = (argc == 4) ? std::max(1, std::stoi(argv[3])) : 200;
            return cmd_verbalization_bench(argv[2], iters);
        }
        if (mode == "--render-holos") return cmd_render_holos(argc, argv);
        if (mode == "--render-supertonic") return cmd_render_supertonic(argc, argv);
        if (mode == "--contextual-stress") return cmd_contextual_stress(argc, argv);
        throw std::runtime_error("unknown_mode: " + mode);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
