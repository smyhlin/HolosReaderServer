#include <openssl/sha.h>
#include "holos/supertonic.hpp"
#include "holos/assets.hpp"
#include "holos/runtime.hpp"
#include "frontend.hpp"
#include "json.hpp"
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <unicode/normalizer2.h>
#include <unicode/uchar.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <cctype>

namespace holos {
void bind_api(const std::filesystem::path&);
namespace {
using Json = nlohmann::json;
Json metadata(const std::filesystem::path& root, const std::string& name) {
    auto bytes = checked_asset(root,name);
    return Json::parse(bytes);
}
struct Style {
    I64 shape;
    F32 values;
    explicit Style(const Json& style) : shape(style.at("dims").get<I64>()) {
        for (auto& batch : style.at("data"))
            for (auto& row : batch)
                for (auto& number : row) values.push_back(number.get<float>());
    }
};

std::string prepare(std::string_view raw, bool ensure_terminal = true) {
    UErrorCode status = U_ZERO_ERROR;
    const auto* normalizer = icu::Normalizer2::getNFKDInstance(status);
    if (U_FAILURE(status)) throw RuntimeError("unicode_setup");
    auto normalized = normalizer->normalize(icu::UnicodeString::fromUTF8(raw),status);
    if (U_FAILURE(status)) throw RuntimeError("unicode_normalize");
    icu::UnicodeString cleaned;
    for (int i=0; i<normalized.length();) {
        auto cp = normalized.char32At(i);
        i += U16_LENGTH(cp);
        if (((cp>=0x1f600 && cp<=0x1f64f) || (cp>=0x1f680 && cp<=0x1f6ff)) || (cp>=0x1f300 && cp<=0x1f5ff) ||
            (cp>=0x1f700 && cp<=0x1faff) || (cp>=0x2600 && cp<=0x27bf) ||
            (cp>=0x1f1e6 && cp<=0x1f1ff) || cp==0xa9 || cp=='\\') continue;
        if (cp==0x2013 || cp==0x2014 || cp==0x2011) cp='-';
        if (cp==0x201c || cp==0x201d) cp='"';
        if (cp==0x2018 || cp==0x2019 || cp==0xb4 || cp==96) cp=39;
        if (u_isUWhiteSpace(cp) || cp=='_' || cp=='[' || cp==']' || cp=='|' ||
            cp=='/' || cp=='#' || cp==0x2190 || cp==0x2192) cp=' ';
        if (cp==' ' && (cleaned.isEmpty() || cleaned.endsWith(" "))) continue;
        if (cp<128 && std::string_view(",.!?;:'").find(static_cast<char>(cp))!=std::string_view::npos
            && cleaned.endsWith(" ")) cleaned.truncate(cleaned.length()-1);
        if ((cp==39 || cp==34) && !cleaned.isEmpty() && cleaned.charAt(cleaned.length()-1)==cp) continue;
        cleaned.append(cp);
    }
    cleaned.trim();
    if (cleaned.isEmpty()) return {};
    static const auto terminal=icu::UnicodeString::fromUTF8(".!?;:,'\")]}…。」』】〉》›»");
    if (ensure_terminal && terminal.indexOf(cleaned.charAt(cleaned.length()-1)) < 0) cleaned.append('.');
    std::string result;
    cleaned.toUTF8String(result);
    return "<uk>"+result+"</uk>";
}

std::pair<std::string_view, std::string_view> split_over_budget(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    if (text.size() < 2) return {{}, {}};
    const size_t mid = text.size() / 2;
    auto best_at = [&](auto pred) -> size_t {
        size_t best = std::string_view::npos;
        size_t best_dist = text.size();
        for (size_t i = 1; i + 1 < text.size(); ++i) {
            if (!std::isspace(static_cast<unsigned char>(text[i]))) continue;
            if (!pred(i)) continue;
            const size_t d = i > mid ? i - mid : mid - i;
            if (d < best_dist) { best_dist = d; best = i; }
        }
        return best;
    };
    auto is_sentence_before = [&](size_t i) {
        char p = text[i - 1];
        if (p == '.' || p == '!' || p == '?') return true;
        if (i >= 3 && static_cast<unsigned char>(text[i-3]) == 0xE2 &&
            static_cast<unsigned char>(text[i-2]) == 0x80 && static_cast<unsigned char>(text[i-1]) == 0xA6) return true;
        return false;
    };
    auto is_clause_before = [&](size_t i) {
        char p = text[i - 1];
        return p == ';' || p == ':' || p == ',' || p == '-';
    };
    size_t pos = best_at(is_sentence_before);
    if (pos == std::string_view::npos) pos = best_at(is_clause_before);
    if (pos == std::string_view::npos) pos = best_at([&](size_t) { return true; });
    if (pos == std::string_view::npos) return {{}, {}};
    auto left = text.substr(0, pos);
    auto right = text.substr(pos);
    while (!left.empty() && std::isspace(static_cast<unsigned char>(left.back()))) left.remove_suffix(1);
    while (!right.empty() && std::isspace(static_cast<unsigned char>(right.front()))) right.remove_prefix(1);
    if (left.empty() || right.empty()) return {{}, {}};
    return {left, right};
}


class SupertonicModel {
    Ort::Env env_{ORT_LOGGING_LEVEL_FATAL,"supertonic"};
    Ort::MemoryInfo memory_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,OrtMemTypeDefault);
    std::vector<Ort::Session> graphs_;
    I64 index_;

    template<class T>
    Ort::Value tensor(std::vector<T>& data, const I64& dims) {
        return Ort::Value::CreateTensor<T>(memory_,data.data(),data.size(),dims.data(),dims.size());
    }
    Ort::Value run(size_t graph, std::initializer_list<const char*> names,
                   std::initializer_list<const OrtValue*> inputs) {
        Ort::AllocatorWithDefaultOptions allocator;
        auto output = graphs_[graph].GetOutputNameAllocated(0,allocator);
        const char* name = output.get();
        OrtValue* value = nullptr;
        Ort::ThrowOnError(Ort::GetApi().Run(graphs_[graph],nullptr,names.begin(),inputs.begin(),
                          names.size(),&name,1,&value));
        return Ort::Value(value);
    }
public:
    SupertonicModel(const std::filesystem::path& root,unsigned threads)
        : index_(metadata(root,"onnx/unicode_indexer.json").get<I64>()) {
        verify_asset(root,"LICENSE");
        verify_asset(root,"onnx/tts.json"); // fixed dimensions below belong to this asset digest
        env_.DisableTelemetryEvents();
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(threads);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning","0");
        for (const auto* file : {"onnx/duration_predictor.onnx","onnx/text_encoder.onnx",
                                 "onnx/vector_estimator.onnx","onnx/vocoder.onnx"}) {
            verify_asset(root,file);
            graphs_.emplace_back(env_,(root/file).c_str(),options);
        }
    }
    EngineResult render(std::string_view raw,float speed,PcmSink& sink,Style& duration,Style& voice,
                        bool ensure_terminal=true,bool allow_split=true,int depth=0,
                        const std::function<void(std::size_t)>& on_rendered_count={}) {
        auto tagged=prepare(raw, ensure_terminal);
        if (tagged.empty()) return EngineResult::failed;
        auto text=icu::UnicodeString::fromUTF8(tagged);
        I64 ids;
        for (int i=0; i<text.length(); ++i) {
            size_t c=text.charAt(i);
            if (c<index_.size() && index_[c]>=0) ids.push_back(index_[c]);
            else if (u_isUWhiteSpace(c)) ids.push_back(std::max<int64_t>(0,index_[' ']));
        }
        if (ids.empty()) return EngineResult::failed;
        auto split_and_render = [&]() -> EngineResult {
            if (depth >= 6) return EngineResult::failed;
            auto [left, right] = split_over_budget(raw);
            if (left.empty() || right.empty()) return EngineResult::failed;
            auto r1 = render(left, speed, sink, duration, voice, false, true, depth + 1);
            if (r1 != EngineResult::completed) return r1;
            if (sink.cancelled()) return EngineResult::cancelled;
            return render(right, speed, sink, duration, voice, ensure_terminal, true, depth + 1);
        };
        if (ids.size() > 2048) return allow_split ? split_and_render() : EngineResult::failed;
        int64_t n=ids.size();
        F32 mask(n,1.f);
        auto ti=tensor(ids,{1,n}), tm=tensor(mask,{1,1,n});
        auto dp=tensor(duration.values,duration.shape), ttl=tensor(voice.values,voice.shape);
        if (sink.cancelled()) return EngineResult::cancelled;
        auto prediction=run(0,{"text_ids","style_dp","text_mask"},{ti,dp,tm});
        float seconds=prediction.GetTensorData<float>()[0]/speed;
        if (!std::isfinite(seconds)) return EngineResult::failed;
        if (allow_split && seconds > 29.0f) return split_and_render();
        int64_t length=std::max<int64_t>(512,std::clamp(seconds,.15f,30.f)*44100);
        int64_t frames=(length+3071)/3072;
        if (sink.cancelled()) return EngineResult::cancelled;
        auto emb=run(1,{"text_ids","style_ttl","text_mask"},{ti,ttl,tm});
        F32 noise(144*frames), ones(frames,1.f), step(1), total{5.f};
        // S84: Deterministic seed from (raw, speed, style, depth) so post-start Opus retries replay identical PCM/Opus frames.
        SHA256_CTX seed_ctx;
        SHA256_Init(&seed_ctx);
        SHA256_Update(&seed_ctx, raw.data(), raw.size());
        const auto speed_milli = static_cast<std::int32_t>(std::lround(speed * 1000.0f));
        SHA256_Update(&seed_ctx, &speed_milli, sizeof(speed_milli));
        SHA256_Update(&seed_ctx, &depth, sizeof(depth));
        const std::size_t dp_n = std::min<std::size_t>(duration.values.size(), 16);
        const std::size_t ttl_n = std::min<std::size_t>(voice.values.size(), 16);
        if (dp_n) SHA256_Update(&seed_ctx, duration.values.data(), dp_n * sizeof(float));
        if (ttl_n) SHA256_Update(&seed_ctx, voice.values.data(), ttl_n * sizeof(float));
        unsigned char seed_digest[SHA256_DIGEST_LENGTH];
        SHA256_Final(seed_digest, &seed_ctx);
        std::array<std::uint32_t, 8> seed_words{};
        for (std::size_t wi = 0; wi < seed_words.size(); ++wi) {
            seed_words[wi] = (static_cast<std::uint32_t>(seed_digest[wi * 4]) << 24) |
                             (static_cast<std::uint32_t>(seed_digest[wi * 4 + 1]) << 16) |
                             (static_cast<std::uint32_t>(seed_digest[wi * 4 + 2]) << 8) |
                             static_cast<std::uint32_t>(seed_digest[wi * 4 + 3]);
        }
        std::seed_seq seed_seq(seed_words.begin(), seed_words.end());
        std::mt19937 rng(seed_seq);
        std::normal_distribution<float> gaussian;
        for (auto& v:noise) v=gaussian(rng);
        auto latent=tensor(noise,{1,144,frames}), lm=tensor(ones,{1,1,frames});
        auto current=tensor(step,{1}), steps=tensor(total,{1});
        for (int i=0;i<5;++i) {
            if (sink.cancelled()) return EngineResult::cancelled;
            step[0]=i;
            latent=run(2,{"noisy_latent","text_emb","style_ttl","text_mask","latent_mask","current_step","total_step"},
                         {latent,emb,ttl,tm,lm,current,steps});
        }
        if (sink.cancelled()) return EngineResult::cancelled;
        auto audio=run(3,{"latent"},{latent});
        size_t count=std::min<size_t>(length,audio.GetTensorTypeAndShapeInfo().GetElementCount());
        const auto* samples=audio.GetTensorData<float>();
        return emit_supertonic_float_pcm(samples, count, sink, on_rendered_count);
    }
};

class Supertonic final : public Engine {
    std::shared_ptr<SupertonicModel> model_;
    std::string voice_, recipe_;
    Style duration_, style_;
    bool prepared_;
public:
    Supertonic(std::shared_ptr<SupertonicModel> model,std::string voice,const Json& style,bool prepared=false)
        : model_(std::move(model)), voice_("supertonic-3-"+voice),
          recipe_(voice_+(prepared ? "-uk-5step-prepared-r2" : "-uk-5step-r2")),
          duration_(style.at("style_dp")), style_(style.at("style_ttl")), prepared_(prepared) {}

    std::string_view backend() const noexcept override { return "supertonic-3-ort-cpu"; }
    std::string_view model_id() const noexcept override { return "supertonic-3"; }
    std::string_view voice() const noexcept override { return voice_; }
    std::string_view recipe() const noexcept override { return recipe_; }
    int rate() const noexcept override { return 44100; }
    std::string_view offline_timing_granularity() const noexcept override {
        return prepared_ ? "sentence" : "block";
    }
    bool supports_prepared_text() const noexcept override { return prepared_; }
    bool valid_prepared_text(std::string_view text) const override {
        return !frontend::has_literal_digits(text);
    }
    EngineResult synthesize(std::string_view text,float speed,PcmSink& sink) override {
        return model_->render(text,speed,sink,duration_,style_);
    }
    EngineResult synthesize_prepared(std::string_view text,float speed,PcmSink& sink) override {
        // Bound graph work while keeping clauses together. A slower speed needs a
        // smaller window to stay within the model's duration and memory budget.
        const auto limit=static_cast<std::size_t>(std::clamp(180.f*speed,90.f,240.f));
        const auto spans=frontend::plan_speech_spans(text,limit,true);
        std::uint64_t rendered_frames=0;
        PcmSink counted([&]{ return sink.cancelled(); }, [&](std::span<const std::int16_t> pcm) {
            if (!sink.send(pcm)) return false;
            rendered_frames += pcm.size();
            return true;
        });
        bool emitted=false;
        for (std::size_t i=0; i<spans.size(); ++i) {
            if (sink.cancelled()) return EngineResult::cancelled;
            const bool terminal = (i + 1 == spans.size()) || (spans[i + 1].break_before == frontend::SpanBreak::Sentence);
            const std::uint64_t span_start = rendered_frames;
            const auto on_count = [&](std::size_t frame_count) {
                if (frame_count > 0 && spans[i].utf16_end > spans[i].utf16_start) {
                    sink.emit_span({spans[i].utf16_start, spans[i].utf16_end,
                                    span_start, span_start + frame_count});
                }
            };
            const auto result=model_->render(spans[i].text,speed,counted,duration_,style_,terminal,false,0,on_count);
            if (result!=EngineResult::completed) return result;
            emitted=true;
        }
        return emitted ? EngineResult::completed : EngineResult::failed;
    }
};
}
EngineResult emit_supertonic_float_pcm(const float* samples, std::size_t count, PcmSink& sink,
                                       const std::function<void(std::size_t)>& on_rendered_count) {
    if (!samples || count == 0) return EngineResult::failed;
    for (std::size_t i = 0; i < count; ++i) {
        if (!std::isfinite(samples[i])) return EngineResult::failed;
    }
    if (on_rendered_count) on_rendered_count(count);
    std::vector<std::int16_t> pcm;
    for (std::size_t offset = 0; offset < count;) {
        const auto size = std::min<std::size_t>(4096, count - offset);
        pcm.resize(size);
        for (std::size_t i = 0; i < size; ++i) {
            const float v = samples[offset + i];
            pcm[i] = static_cast<std::int16_t>(std::nearbyint(std::clamp(v, -1.f, 1.f) * 32767.f));
        }
        if (!sink.send(pcm)) return EngineResult::cancelled;
        offset += size;
    }
    return EngineResult::completed;
}
std::shared_ptr<Engine> open_supertonic(const std::filesystem::path& assets,const std::filesystem::path& lib,
                                       unsigned threads,std::string voice) {
    if (voice.size()!=2 || (voice[0]!='F' && voice[0]!='M') || voice[1]<'1' || voice[1]>'5')
        throw RuntimeError("invalid_supertonic_voice");
    bind_api(lib);
    return std::make_shared<Supertonic>(std::make_shared<SupertonicModel>(assets,threads),voice,
                                        metadata(assets,"voice_styles/"+voice+".json"));
}

std::vector<std::shared_ptr<Engine>> open_supertonic_presets(const std::filesystem::path& assets,
                                                           const std::filesystem::path& lib,unsigned threads) {
    bind_api(lib);
    auto model=std::make_shared<SupertonicModel>(assets,threads);
    std::vector<std::shared_ptr<Engine>> voices;
    for (char gender : {'F','M'}) {
        for (char number='1';number<='5';++number) {
            const std::string preset{gender,number};
            const std::string id{gender=='F'?'f':'m',number};
            voices.push_back(std::make_shared<Supertonic>(model,id,metadata(assets,"voice_styles/"+preset+".json"),true));
        }
    }
    return voices;
}
}
