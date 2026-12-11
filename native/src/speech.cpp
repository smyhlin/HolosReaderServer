// MIT port of patriotyk/HolosTTS ONNX streaming; see LICENSE-HolosTTS.txt.
#include "holos/speech.hpp"
#include "holos/voice_encoder.hpp"
#include "holos/assets.hpp"
#include "frontend.hpp"
#include "speech_span.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <deque>
#include <unordered_map>
#include <mutex>
#include <optional>
#include <numeric>

namespace holos {
namespace {
constexpr int SAMPLE_RATE = 24000, STEP = 600, MAX_FRAMES = 1000, MAX_TOKENS = 512;
constexpr int CHUNK = 40, CONTEXT = 20, MARGIN = (SAMPLE_RATE * 3) / 100, FADE = 160, TAIL_FADE = 72;
static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float)==4);
std::optional<char32_t> symbol(std::string_view text) {
    if(text.empty()) return std::nullopt;
    const auto k=static_cast<unsigned char>(text[0]);
    const std::size_t n = k<0x80 ? 1 : k<0xe0 ? 2 : k<0xf0 ? 3 : 4;
    if(text.size()!=n) return std::nullopt;
    char32_t cp = k & (n==1 ? 127 : (1u<<(7-n))-1);
    for(std::size_t i=1;i<n;++i) cp=(cp<<6) | (static_cast<unsigned char>(text[i])&63);
    return cp; // String is decoded by the JSON library and digest-pinned.
}
const F32& float_data(const Tensor& x, const I64& shape) {
    const auto* f=std::get_if<F32>(&x.values);
    std::size_t n=1;
    for(auto d:shape) n*=static_cast<std::size_t>(d); // established bounds
    if(!f||x.shape!=shape||f->size()!=n||
       !std::ranges::all_of(*f,[](float v){return std::isfinite(v);}))
        throw RuntimeError("invalid_model_tensor");
    return *f;
}
I64 alignment(const I64& durations) {
    I64 result;
    for(std::size_t i=0;i<durations.size();++i) {
        const auto d=durations[i];
        if(d<0||d>MAX_FRAMES-static_cast<std::int64_t>(result.size()))
            throw RuntimeError("invalid_model_duration");
        result.resize(result.size()+static_cast<std::size_t>(d),static_cast<std::int64_t>(i));
    }
    if(result.empty()) throw RuntimeError("empty_model_duration");
    return result;
}
std::vector<Tensor> run(Runtime& r,Stage s,const Inputs& inputs,
                        std::initializer_list<std::string_view> outputs) {
    auto result=r.infer(s,inputs,{outputs.begin(),outputs.size()});
    if(result.size()!=outputs.size()) throw RuntimeError("missing_model_output");
    return result;
}
}
std::span<const HolosPreset> holos_presets() {
    static constexpr HolosPreset presets[]{HolosPreset{0}, HolosPreset{1}, HolosPreset{3}, HolosPreset{11}, HolosPreset{12}, HolosPreset{16}, HolosPreset{17}, HolosPreset{18}, HolosPreset{21}, HolosPreset{24}, HolosPreset{26}, HolosPreset{29}, HolosPreset{30}, HolosPreset{34}, HolosPreset{35}, HolosPreset{36}, HolosPreset{37}, HolosPreset{42}, HolosPreset::speaker43, HolosPreset{53}, HolosPreset{56}, HolosPreset{59}, HolosPreset{67}, HolosPreset{69}, HolosPreset{78}, HolosPreset::speaker84, HolosPreset::haska};
    return presets;
}

struct SpeechModel::State {
    std::mutex lock;
    std::unique_ptr<Runtime> runtime;
    std::unordered_map<char32_t,std::int64_t> ids;
    std::unordered_map<HolosPreset,Tensor> voices;
    std::unique_ptr<frontend::StressDictionary> stress;
    bool fixed_width=false;
    bool prepared_phrases=false;
};
SpeechModel::SpeechModel(const std::filesystem::path& assets,std::unique_ptr<Runtime> runtime,
                         bool fixed_width,bool use_stress,bool load_adaptive,bool load_all,bool int8)
:state_(std::make_unique<State>()) {
    state_->runtime=std::move(runtime);
    state_->fixed_width=fixed_width;
    state_->prepared_phrases=true;
    const auto manifest=checked_holos_asset(assets,"holos_onnx.json",int8);
    const auto m=nlohmann::json::parse(manifest,nullptr,false);
    if(m.is_discarded()||m.at("format")!="holos-onnx"||m.at("format_version")!=2
       ||m.at("sample_rate")!=SAMPLE_RATE||m.at("samples_per_frame")!=STEP
       ||m.at("max_frames")!=MAX_FRAMES||m.at("streaming").at("chunk_frames")!=CHUNK
       ||m.at("streaming").at("context_frames")!=CONTEXT||m.at("vocab").at(0)!="$")
        throw RuntimeError("incompatible_holos_manifest");
    std::int64_t idx=0;
    for(const auto& value:m.at("vocab")) {
        if(const auto ch=symbol(value.get_ref<const std::string&>())) state_->ids[*ch]=idx;
        ++idx;
    }
    const auto load_voice=[&](std::string_view asset) {
        const auto bytes=checked_asset(assets,asset);
        F32 voice;
        for(std::size_t i=0;i<bytes.size();i+=4) {
            std::uint32_t v=0;
            for(unsigned j=0;j<4;++j) v |= std::uint32_t{bytes[i+j]}<<(8*j);
            const auto f=std::bit_cast<float>(v);
            if(!std::isfinite(f)) throw RuntimeError("invalid_voice_data");
            voice.push_back(f);
        }
        return Tensor{{1,256},std::move(voice)};
    };
    for (const auto preset : holos_presets()) {
        if (load_all || preset==HolosPreset::speaker84 || (load_adaptive && preset==HolosPreset::speaker43)) {
            state_->voices.emplace(preset,load_voice("speaker-"+std::to_string(static_cast<int>(preset))+".f32le"));
        }
    }
    if(use_stress) {
        verify_asset(assets,"stress.native.tsv");
        state_->stress=std::make_unique<frontend::StressDictionary>(assets/"stress.native.tsv");
    }
}
SpeechModel::~SpeechModel()=default;

void SpeechModel::render(std::string_view text,float speed,const Cancel& stop,const Emit& emit,bool prepared,HolosPreset preset,
                         const SpeakerEmbedding* speaker,const SpanEmit& span_emit) {
    render_float(text,speed,stop,[&](auto normalized) {
        std::vector<std::int16_t> pcm;
        pcm.reserve(normalized.size());
        for (float sample:normalized)
            pcm.push_back(static_cast<std::int16_t>(std::nearbyint(32767.0f*sample)));
        return emit(pcm);
    },prepared,preset,speaker,span_emit);
}

void SpeechModel::render_float(std::string_view text,float speed,const Cancel& stop,const FloatEmit& emit,
                               bool prepared,HolosPreset preset,const SpeakerEmbedding* speaker,
                               const SpanEmit& span_emit) {
    render_float_impl(text,speed,stop,emit,prepared,preset,true,speaker,span_emit);
}

void SpeechModel::render_prepared_no_implicit_pause(std::string_view text,float speed,const Cancel& stop,
                                                     const Emit& emit,HolosPreset preset) {
    if(state_->stress) throw RuntimeError("paced_prepared_disallows_native_stress");
    render_float_impl(text,speed,stop,[&](auto normalized) {
        std::vector<std::int16_t> pcm;
        pcm.reserve(normalized.size());
        for(float x:normalized) pcm.push_back(static_cast<std::int16_t>(std::nearbyint(32767.0f*x)));
        return emit(pcm);
    },true,preset,false,nullptr,{});
}

void SpeechModel::render_float_impl(std::string_view text,float speed,const Cancel& stop,const FloatEmit& emit,
                                    bool prepared,HolosPreset preset,bool implicit_pauses,
                                    const SpeakerEmbedding* speaker,const SpanEmit& span_emit) {
    if(!std::isfinite(speed) || speed<0.5f || speed>2.5f)
        throw RuntimeError("invalid_speed");
    auto& state=*state_;
    std::lock_guard lock(state.lock); // Triton and ORT sessions are reused per instance
    auto& r=*state.runtime;
    const auto selected=state.voices.find(preset);
    if (!speaker && selected==state.voices.end()) throw RuntimeError("voice_not_loaded");
    const auto& voice=speaker ? speaker->tensor_ : selected->second;
    bool emitted=false;
    const bool long_phrases=prepared;
    const auto limit=long_phrases
        ? static_cast<std::size_t>(std::clamp(static_cast<int>(180.f*std::clamp(speed,.6f,1.5f)),90,220))
        : std::size_t{100};
    const std::string planned_input = prepared ? std::string(text) : frontend::spell_literal_digits(text);
    const bool exact_u16 = prepared || (planned_input == text);
    auto spans=frontend::plan_speech_spans(planned_input,limit,long_phrases);
    struct Phrase { std::string text; frontend::SpanBreak brk; std::size_t limit; std::size_t utf16_start; std::size_t utf16_end; };
    std::deque<Phrase> pending;
    for (auto& item : spans) pending.push_back({std::move(item.text),item.break_before,limit,item.utf16_start,item.utf16_end});
    std::uint64_t emitted_frames = 0;
    while (!pending.empty()) {
        auto [span,brk,bound,u16_start,u16_end]=std::move(pending.front());
        pending.pop_front();
        const auto shorten=[&] {
            if (!long_phrases || bound<=50) return false;
            const auto smaller=std::max(std::size_t{50},bound/2);
            auto pieces=frontend::plan_speech_spans(span,smaller,true);
            if (pieces.size()<=1) return false;
            for (size_t idx = pieces.size(); idx-- > 0;) {
                const auto piece_brk = (idx == 0) ? brk : pieces[idx].break_before;
                pending.push_front({std::move(pieces[idx].text), piece_brk, smaller,
                                    u16_start + pieces[idx].utf16_start,
                                    u16_start + pieces[idx].utf16_end});
            }
            return true;
        };
        if(stop()) return;
        if(!frontend::contains_ukrainian(span)) continue;
        const auto stressed = state.stress ? state.stress->apply(span) : span;
        auto tokens=frontend::encode_with_boundaries(frontend::ipa(stressed),state.ids);
        if(tokens.size()<=2) continue;
        if(tokens.size()>MAX_TOKENS) {
            if (shorten()) continue;
            throw RuntimeError("too_many_model_tokens");
        }
        const auto length=static_cast<std::int64_t>(tokens.size());
        const auto enc=run(r,Stage::encoder,
             {{"tokens",{{1,length},std::move(tokens)}},{"voice",voice},{"speed",{{1},F32{speed}}}},
             {"acoustic_tokens","prosodic_tokens","durations"});
        if(stop()) return;
        float_data(enc[0],{1,512,length}); float_data(enc[1],{1,length,512});
        const auto* durations=std::get_if<I64>(&enc[2].values);
        if(!durations||enc[2].shape!=I64{1,length}||durations->size()!=static_cast<std::size_t>(length))
            throw RuntimeError("invalid_model_durations");
        if (long_phrases && std::accumulate(durations->begin(),durations->end(),std::int64_t{0})>MAX_FRAMES && shorten())
            continue;
        const auto align=alignment(*durations);
        const auto frames=static_cast<int>(align.size());
        const auto pros=run(r,Stage::prosody,
             {{"prosodic_tokens",enc[1]},{"frame_to_token",{{frames},align}},{"voice",voice}},
             {"f0","energy"});
        if(stop()) return;
        const auto& f0=float_data(pros[0],{1,2*frames});
        const auto& energy=float_data(pros[1],{1,2*frames});
        const auto src=run(r,Stage::source,{{"f0",pros[0]}},{"source"});
        if(stop()) return;
        const auto& source=float_data(src[0],{1,STEP*frames});
        if (!detail::decode_and_emit_speech_span(
                r, enc[0], *durations, align, f0, energy, source, voice, state.fixed_width,
                brk, implicit_pauses, emitted, emitted_frames,
                u16_start, u16_end, exact_u16, stop, emit, span_emit)) {
            return;
        }
    }
}

namespace detail {
bool decode_and_emit_speech_span(
    Runtime& r,
    const Tensor& acoustic_tokens,
    const I64& durations,
    const I64& align,
    const F32& f0,
    const F32& energy,
    const F32& source,
    const Tensor& voice,
    bool fixed_width,
    frontend::SpanBreak brk,
    bool implicit_pauses,
    bool& emitted,
    std::uint64_t& emitted_frames,
    std::size_t u16_start,
    std::size_t u16_end,
    bool exact_u16,
    const SpeechModel::Cancel& stop,
    const SpeechModel::FloatEmit& emit,
    const SpeechModel::SpanEmit& span_emit) {
    const auto frames = static_cast<int>(align.size());
    auto skip = std::max(0, static_cast<int>(durations[0]) * STEP - MARGIN);
    int faded = skip ? 0 : FADE;
    const std::uint64_t raw_span_samples = static_cast<std::uint64_t>(frames) * STEP;
    const std::uint64_t initial_skip = static_cast<std::uint64_t>(skip);
    const std::uint64_t expected_span_frames =
        raw_span_samples > initial_skip ? raw_span_samples - initial_skip : 0;
    bool first = true;
    struct WindowBounds { int begin, end, lo, width; };
    const auto window_limit = std::clamp(r.decoder_window_limit(), 1U, 8U);
    std::vector<WindowBounds> bounds;
    std::vector<DecoderWindow> windows;
    bounds.reserve(window_limit);
    windows.reserve(window_limit);
    for (int next = 0; next < frames;) {
        if (stop()) return false;
        bounds.clear();
        windows.clear();
        while (next < frames && windows.size() < window_limit) {
            const int end = std::min(next + CHUNK, frames), padding = CHUNK + 2 * CONTEXT;
            int lo = std::max(next - CONTEXT, 0), hi = std::min(frames, end + CONTEXT);
            if (fixed_width) {
                lo = std::min(lo, std::max(0, frames - padding));
                hi = std::min(frames, lo + padding);
            }
            const auto width = hi - lo;
            if (!bounds.empty() && bounds.front().width != width) break;
            bounds.push_back({next, end, lo, width});
            windows.push_back({
                acoustic_tokens, std::span(align).subspan(lo, width),
                std::span(f0).subspan(lo * 2, width * 2), std::span(energy).subspan(lo * 2, width * 2),
                std::span(source).subspan(lo * STEP, width * STEP), voice,
            });
            next += CHUNK;
        }
        auto decoded = r.decode_windows(windows);
        if (decoded.size() != windows.size()) throw RuntimeError("missing_model_output");
        for (std::size_t wi = 0; wi < decoded.size(); ++wi) {
            if (stop()) return false;
            const auto [a, b, lo, w] = bounds[wi];
            const auto& audio = float_data(decoded[wi], {1, w * STEP});
            auto start = (a - lo) * STEP;
            const auto end = (b - lo) * STEP, drop = std::min(skip, end - start);
            skip -= drop;
            start += drop;
            F32 pcm;
            pcm.reserve(end - start);
            for (int i = start; i < end; ++i) {
                const float gain = faded < FADE ? static_cast<float>(++faded) / FADE : 1.0f;
                pcm.push_back(std::clamp(audio[i] * gain, -0.98f, 0.98f));
            }
            if (pcm.empty()) continue;
            if (b == frames) {
                const int tf = std::min<int>(TAIL_FADE, static_cast<int>(pcm.size()));
                if (tf > 1) {
                    const int base = static_cast<int>(pcm.size()) - tf;
                    for (int t = 0; t < tf; ++t) {
                        pcm[base + t] *= static_cast<float>(tf - 1 - t) / static_cast<float>(tf);
                    }
                }
            }
            if (first) {
                if (implicit_pauses && emitted) {
                    if (brk == frontend::SpanBreak::Sentence) {
                        static constexpr float pause[SAMPLE_RATE / 10]{};
                        if (!emit(pause)) return false;
                        emitted_frames += SAMPLE_RATE / 10;
                    } else if (brk == frontend::SpanBreak::Clause) {
                        static constexpr float clause_pause[(SAMPLE_RATE * 35) / 1000]{};
                        if (!emit(clause_pause)) return false;
                        emitted_frames += (SAMPLE_RATE * 35) / 1000;
                    }
                }
                if (span_emit && exact_u16 && expected_span_frames > 0 && u16_end > u16_start) {
                    span_emit(u16_start, u16_end, emitted_frames, emitted_frames + expected_span_frames);
                }
            }
            if (!emit(pcm)) return false;
            emitted_frames += pcm.size();
            first = false;
            emitted = true;
        }
    }
    return true;
}
} // namespace detail
}
