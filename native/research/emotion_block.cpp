#include "emotion_block.hpp"
#include "holos/recipe_identity.hpp"
#include "ort_api.hpp"
#include "frontend.hpp"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace holos::research {
namespace {
constexpr std::array<std::uint32_t,7> multiples{1040,1060,1080,930,960,1050,1000};
constexpr std::array<std::uint32_t,7> pauses{160,130,120,250,200,140,180};
void require(bool ok,const char* message) { if(!ok) throw BlockError(message); }
bool identifier(std::string_view s) {
    return !s.empty() && s.size()<=128 && std::ranges::all_of(s,[](unsigned char c) {
        return (c>='a'&&c<='z') || (c>='A'&&c<='Z') || (c>='0'&&c<='9') || c=='_' || c=='-' || c=='.';
    });
}
class Hash {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx_{EVP_MD_CTX_new(),EVP_MD_CTX_free};
public:
    Hash() { require(ctx_ && EVP_DigestInit_ex(ctx_.get(),EVP_sha256(),nullptr)==1,"digest_setup"); }
    void raw(const void* p,std::size_t n) { require(EVP_DigestUpdate(ctx_.get(),p,n)==1,"digest_update"); }
    void raw(std::string_view s) { raw(s.data(),s.size()); }
    void digest(const Digest& d) { raw(d.bytes.data(),d.bytes.size()); }
    void u8(unsigned char n) { raw(&n,1); }
    void u32(std::uint32_t n) {
        const std::array<unsigned char,4> b={static_cast<unsigned char>(n>>24),static_cast<unsigned char>(n>>16),
            static_cast<unsigned char>(n>>8),static_cast<unsigned char>(n)};
        raw(b.data(),4);
    }
    void framed(std::string_view s) { require(s.size()<=UINT32_MAX,"field_size"); u32(s.size()); raw(s); }
    Digest finish() {
        Digest d; unsigned n=0;
        require(EVP_DigestFinal_ex(ctx_.get(),d.bytes.data(),&n)==1 && n==32,"digest_final");
        return d;
    }
};
void verify(const std::filesystem::path& path,std::uintmax_t expected_sz,std::string_view expected_hash) {
    require(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path)==expected_sz,"asset_size");
    Hash hash;
    std::ifstream in(path,std::ios::binary);
    require(in.good(),"asset_open");
    std::array<char,16384> buf{};
    while(in) {
        in.read(buf.data(),buf.size());
        hash.raw(buf.data(),in.gcount());
    }
    require(in.eof() && !in.bad() && hash.finish().hex()==expected_hash,"asset_digest");
}
std::u16string utf16(std::string_view text) {
    const auto unicode=icu::UnicodeString::fromUTF8(icu::StringPiece(text.data(),static_cast<int32_t>(text.size())));
    std::u16string out;
    out.reserve(unicode.length());
    for(int32_t i=0;i<unicode.length();++i) out.push_back(unicode[i]);
    return out;
}
bool whitespace(char16_t c) { return u_isWhitespace(c) || u_isJavaSpaceChar(c); }
class Unigram {
    struct Piece {std::int64_t id; double score;};
    std::unordered_map<std::u16string,Piece> table_;
    std::size_t longest_=1;
    std::int64_t bos_=0, eos_=2, unk_=3;
public:
    explicit Unigram(const std::filesystem::path& path) {
        std::ifstream in(path);
        auto root=nlohmann::json::parse(in);
        const auto& vocab=root.at("model").at("vocab");
        require(vocab.is_array() && !vocab.empty() && vocab.size()<=500000,"tokenizer_shape");
        table_.reserve(vocab.size());
        for(std::size_t i=0;i<vocab.size();++i) {
            auto piece=utf16(vocab.at(i).at(0).get_ref<const std::string&>());
            auto score=vocab.at(i).at(1).get<double>();
            require(!piece.empty() && piece.size()<=512 && std::isfinite(score),"tokenizer_piece");
            longest_=std::max(longest_,piece.size());
            table_.insert_or_assign(std::move(piece),Piece{static_cast<std::int64_t>(i),score});
        }
        for(const auto& t:root.at("added_tokens")) {
            const auto id=t.at("id").get<std::int64_t>();
            const auto& name=t.at("content").get_ref<const std::string&>();
            if(name=="<s>") bos_=id;
            if(name=="</s>") eos_=id;
            if(name=="<unk>") unk_=id;
        }
        require(bos_==0 && eos_==2 && unk_==3,"tokenizer_special_ids");
    }
    std::vector<std::int64_t> encode(std::string_view text,bool truncate=false) const {
        require(!text.empty() && text.size()<=emotion_text_cap,"text_bytes");
        auto decoded=utf16(text);
        auto begin=std::ranges::find_if_not(decoded,whitespace);
        auto end=std::find_if_not(decoded.rbegin(),decoded.rend(),whitespace).base();
        require(begin<end,"empty_text");
        std::u16string s;
        s.reserve(decoded.size()+1);
        bool previous_space=true;
        for(auto p=begin;p!=end;++p) {
            const auto ws=whitespace(*p);
            if((ws && !previous_space)||(!ws && previous_space && s.empty())) s.push_back(u'▁');
            if(!ws) s.push_back(*p);
            previous_space=ws;
        }
        struct Path {double score=-std::numeric_limits<double>::infinity(); std::size_t len=1; std::int64_t id=3;};
        std::vector<Path> seen(s.size()+1);
        seen[0].score=0;
        for(std::size_t i=0;i<s.size();++i) {
            if(!std::isfinite(seen[i].score)) continue;
            const auto max_end=std::min(s.size(),i+longest_);
            bool found=false;
            for(std::size_t j=i+1;j<=max_end;++j) {
                auto it=table_.find(s.substr(i,j-i));
                if(it==table_.end()) continue;
                found=true;
                const auto score=seen[i].score+it->second.score;
                if(score>seen[j].score) seen[j]={score,j-i,it->second.id};
            }
            if(!found && seen[i].score-25>seen[i+1].score) seen[i+1]={seen[i].score-25,1,unk_};
        }
        std::vector<std::int64_t> ids{eos_};
        for(auto i=s.size();i>0;) {
            const auto& p=seen[i];
            if(!truncate && ids.size()>=emotion_token_cap-1) throw BlockError("token_cap_with_specials");
            ids.push_back(p.id);
            i-=p.len;
        }
        ids.push_back(bos_);
        std::ranges::reverse(ids);
        if(ids.size()>emotion_token_cap) {
            ids.resize(emotion_token_cap);
            ids.back()=eos_;
        }
        return ids;
    }
};
Digest decision_digest(const Decision& d) {
    Hash h; h.raw("holos-emotion-block-decision-v1\n");
    h.digest(d.input); h.digest(d.joined); h.u32(d.speed_milli); h.u32(d.pause_ms);h.u32(emotion_rate);
    return h.finish();
}
}

std::string Digest::hex() const {
    std::string out; out.reserve(64); constexpr char lookup[]="0123456789abcdef";
    for(auto c:bytes) { out.push_back(lookup[c>>4]); out.push_back(lookup[c&15]); }
    return out;
}
Digest sha256(std::string_view s) { Hash h;h.raw(s);return h.finish(); }
std::string profile_recipe(std::span<const Voice> allowlist) {
    require(!allowlist.empty() && allowlist.size()<=2,"voice_allowlist_size");
    Hash h; h.raw("holos-emotion-profile-v2\n"); h.framed(emotion_option);
    h.framed(pinned_f16_graph_sha); h.framed(pinned_f16_tokenizer_sha);
    h.u32(emotion_rate); h.u32(emotion_token_cap); h.u32(emotion_voice_transition_pause_ms);
    h.u32(allowlist.size());
    for(const auto& v:allowlist) {
        require(identifier(v.id)&&identifier(v.recipe)&&identifier(v.offline_recipe)&&
                identifier(v.adaptive_offline_recipe),"voice_identifier");
        require(v.adaptive_offline_recipe==adaptive_offline_voice_recipe(v.offline_recipe),
                "voice_transition_recipe_mismatch");
        require(v.preset==HolosPreset::speaker84 || v.preset==HolosPreset::speaker43,"voice_speaker_preset");
        h.framed(v.id); h.framed(v.recipe); h.framed(v.offline_recipe); h.framed(v.adaptive_offline_recipe);
        h.u32(v.preset==HolosPreset::speaker84?84:43);
    }
    return "emotion-block-f16-v2-"+h.finish().hex();
}
std::string exact_join(const Block& block) {
    require(!block.pieces.empty() && block.pieces.size()<=emotion_segment_cap,"segment_cap");
    std::string s;
    for(const auto& seg:block.pieces) {
        require(!seg.text.empty() && seg.text.size()<=emotion_text_cap,"segment_byte_cap");
        if(!s.empty()) s.push_back(' ');
        s+=seg.text;
        require(s.size()<=emotion_text_cap,"joined_byte_cap");
    }
    return s;
}
Digest block_input(const Block& block) {
    Hash h; h.raw("holos-emotion-block-input-v1\n");
    h.u32(block.chapter);h.u32(block.id);h.u32(block.speed_milli);
    h.framed(emotion_mode);h.framed(block.preparation_revision);h.framed(block.emotion_recipe);
    h.u32(block.pieces.size());
    for(const auto& p:block.pieces) {
        h.framed(p.text);h.framed(p.voice);h.framed(p.recipe);h.u8(p.sentence_end);
    }
    return h.finish();
}
Digest ordered_plan(std::string_view domain,std::span<const Block> blocks,std::span<const Digest> digests) {
    require(domain=="holos-emotion-plan-input-v1\n" || domain=="holos-emotion-plan-decisions-v1\n","plan_domain");
    require(!blocks.empty() && blocks.size()<=emotion_job_block_cap && blocks.size()==digests.size(),"plan_cap");
    Hash h;h.raw(domain);h.u32(blocks.size());
    for(std::size_t i=0;i<blocks.size();++i) {
        const auto& b=blocks[i];
        require(i==0 || std::pair{blocks[i-1].chapter,blocks[i-1].id}<std::pair{b.chapter,b.id},"plan_order");
        h.u32(b.chapter); h.u32(b.id); h.digest(digests[i]);
    }
    return h.finish();
}
Decision choose(const Block& b,std::string_view joined,const Logits& logits) {
    require(std::ranges::all_of(logits,[](float x){return std::isfinite(x);}),"invalid_logits");
    std::array<double,7> probabilities{};
    for(std::size_t i=0;i<7;++i) probabilities[i]=1/(1+std::exp(-std::clamp(static_cast<double>(logits[i]),-40.0,40.0)));
    auto best=std::max_element(probabilities.begin(),probabilities.begin()+6)-probabilities.begin();
    if(probabilities[best]<=0.55||probabilities[6]>=probabilities[best]) best=6;
    const auto speed=std::clamp((b.speed_milli*multiples[best]+500)/1000,500u,2500u);
    Decision d{block_input(b),sha256(joined),{},speed,pauses[best]};
    d.output=decision_digest(d);
    return d;
}
Digest final_receipt(const Digest& request,const Digest& input_plan,const Digest& pacing_plan,
                     std::span<const Digest> artifacts) {
    require(!artifacts.empty() && artifacts.size()<=emotion_job_block_cap,"artifact_cap");
    Hash h; h.raw("holos-emotion-final-receipt-v1\n");
    h.digest(request); h.digest(input_plan); h.digest(pacing_plan);
    h.u32(artifacts.size()); for(const auto& d:artifacts) h.digest(d);
    return h.finish();
}

struct EmotionClassifier::State {
    Unigram tokenizer;
    Ort::Env env{ORT_LOGGING_LEVEL_FATAL,"holos-emotion-block-research"};
    Ort::Session session{nullptr};
    std::mutex mutex;
    std::condition_variable wake;
    bool active=false, waiter=false;
    const bool quantized;
    State(const std::filesystem::path& graph,const std::filesystem::path& tokenizer_path,bool use_quantized)
      :tokenizer(tokenizer_path),quantized(use_quantized) {
        env.DisableTelemetryEvents();
        Ort::SessionOptions o;
        o.SetIntraOpNumThreads(1);o.SetInterOpNumThreads(1);
        o.AddConfigEntry("session.intra_op.allow_spinning","0");
        session=Ort::Session(env,graph.c_str(),o);
        require(session.GetInputCount()==2 && session.GetOutputCount()==1,"invalid_graph_shape");
        Ort::AllocatorWithDefaultOptions allocator;
        require(std::string_view(session.GetInputNameAllocated(0,allocator).get())=="input_ids" &&
                std::string_view(session.GetInputNameAllocated(1,allocator).get())=="attention_mask" &&
                std::string_view(session.GetOutputNameAllocated(0,allocator).get())=="logits","invalid_graph_io");
    }
};
EmotionClassifier::EmotionClassifier(const std::filesystem::path& graph,const std::filesystem::path& tokenizer,
                                     const std::filesystem::path& ort,bool quantized) {
    constexpr std::string_view graph_sha="d20b9fa79c597e092f79b6e42d44330975e03b8ef70270b987f146868dfcf86b";
    constexpr std::string_view tokenizer_sha="8bf8afbfd11306bd872018c53bfdf2e160a56f8edbcf49933324404791c148d3";
    verify(graph,quantized ? 563120366 : pinned_f16_graph_bytes,quantized ? graph_sha : pinned_f16_graph_sha);
    // Cap tokenizer disk input, then verify exact authoritative bytes.
    auto tokenizer_bytes=std::filesystem::file_size(tokenizer);
    require(tokenizer_bytes>1'000'000 && tokenizer_bytes<32'000'000,"tokenizer_bytes");
    verify(tokenizer,tokenizer_bytes,quantized ? tokenizer_sha : pinned_f16_tokenizer_sha);
    bind_api(ort);
    state_=std::make_unique<State>(graph,tokenizer,quantized);
}
EmotionClassifier::~EmotionClassifier()=default;
std::vector<std::int64_t> EmotionClassifier::tokens(std::string_view text) const { return state_->tokenizer.encode(text,state_->quantized); }
Logits EmotionClassifier::run(std::string_view text,Access access,Clock::time_point deadline,const Stop& stop) {
    auto& s=*state_;
    const auto alive=[&](){
        require(!stop(),"emotion_cancelled");require(Clock::now()<deadline,"emotion_deadline");
    };
    alive();
    {
        std::unique_lock lock(s.mutex);
        if(s.active || s.waiter) {
            require(access==Access::save && !s.waiter,"emotion_busy");
            s.waiter=true;
            try {
                while(s.active) { alive();s.wake.wait_for(lock,std::chrono::milliseconds(10)); }
                s.waiter=false;
            } catch(...) {s.waiter=false;s.wake.notify_all();throw;}
        }
        s.active=true;
    }
    const auto cleanup=[&](State*) {
        std::lock_guard lock(s.mutex);s.active=false;s.wake.notify_all();
    };
    const std::unique_ptr<State,decltype(cleanup)> slot(&s,cleanup);
    auto ids=tokens(text);
    alive();
    std::vector<std::int64_t> mask(ids.size(),1);
    auto mem=Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,OrtMemTypeDefault);
    const std::int64_t dims[]={1,static_cast<std::int64_t>(ids.size())};
    std::array<Ort::Value,2> inputs={
        Ort::Value::CreateTensor<std::int64_t>(mem,ids.data(),ids.size(),dims,2),
        Ort::Value::CreateTensor<std::int64_t>(mem,mask.data(),mask.size(),dims,2)};
    constexpr const char* names[]={"input_ids","attention_mask"};
    constexpr const char* out[]={"logits"};
    Ort::RunOptions options;
    std::jthread monitor([&](std::stop_token quit) {
        while(!quit.stop_requested()) {
            if(stop()||Clock::now()>=deadline) {
                try { options.SetTerminate(); } catch(...) {} return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    try {
        auto result=s.session.Run(options,names,inputs.data(),inputs.size(),out,1);
        monitor.request_stop();alive();
        const auto info=result[0].GetTensorTypeAndShapeInfo();
        const auto expected=s.quantized ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
        require(info.GetElementType()==expected && info.GetShape()==std::vector<std::int64_t>{1,7},"invalid_output");
        Logits decoded{};
        if(s.quantized) {
            std::copy_n(result[0].GetTensorData<float>(),decoded.size(),decoded.begin());
        } else {
            const auto* values=result[0].GetTensorData<Ort::Float16_t>();
            for(std::size_t i=0;i<decoded.size();++i) decoded[i]=values[i].ToFloat();
        }
        require(std::ranges::all_of(decoded,[](float x){return std::isfinite(x);}),"invalid_logits");
        return decoded;
    } catch(const Ort::Exception&) { monitor.request_stop();alive();throw BlockError("emotion_inference_failed"); }
}
ParagraphPacing::ParagraphPacing(const std::filesystem::path& assets,const std::filesystem::path& ort)
    :classifier_(assets/"model_quantized.onnx",assets/"tokenizer.json",ort,true) {
    const std::array<std::string_view,1> joy{{"Я так раділа, коли побачила твоє ім'я в списку переможців!"}};
    const std::array<std::string_view,1> neutral{{"На столі лежали три зошити, а біля них стояла склянка води."}};
    const auto never=[] {return false;};
    const auto a=estimate(joy,1.15,Access::live,never);
    const auto b=estimate(neutral,1.15,Access::live,never);
    require(a.pause_ms==160 && b.pause_ms==180,"emotion_startup_decision_mismatch");
}

ParagraphTempo ParagraphPacing::estimate(std::span<const std::string_view> prepared,double speed,
                                          Access access,const Stop& cancelled) {
    constexpr std::size_t classifier_bytes=4096;
    std::string text;
    for(const auto part:prepared) {
        if(text.size()+1>=classifier_bytes) break;
        if(!text.empty()) text+=' ';
        auto count=std::min(classifier_bytes-text.size(),part.size());
        while(count<part.size() && count && (static_cast<unsigned char>(part[count])&0xc0)==0x80) --count;
        text.append(part.substr(0,count));
        if(count<part.size()) break;
    }
    Block block;
    block.speed_milli=static_cast<std::uint32_t>(std::lround(speed*1000));
    const auto decision=choose(block,text,classifier_.run(text,access,Clock::now()+std::chrono::seconds(4),cancelled));
    return {decision.speed_milli,decision.pause_ms};
}

BlockEngine::BlockEngine(PacingClassifier& classifier,SpeechModel& synth,std::span<const Voice> voices,bool offline_mode)
   :classifier_(classifier),synth_(synth),voices_(voices.begin(),voices.end()),offline_mode_(offline_mode) {
    require(voices_.size()==1 || (voices_.size()==2 && voices_[0].id!=voices_[1].id &&
        voices_[0].recipe!=voices_[1].recipe && voices_[0].offline_recipe!=voices_[1].offline_recipe &&
        voices_[0].adaptive_offline_recipe!=voices_[1].adaptive_offline_recipe &&
        voices_[0].preset!=voices_[1].preset),"duplicate_voice_profile");
    (void)profile_recipe(voices_);
}
std::string BlockEngine::recipe() const {return profile_recipe(voices_);}
const Voice& BlockEngine::voice(const Segment& s) const {
    auto item=std::ranges::find_if(voices_,[&](const auto& v) {
        if (v.id != s.voice) return false;
        if (!offline_mode_) return v.recipe == s.recipe;
        return v.offline_recipe == s.recipe || v.adaptive_offline_recipe == s.recipe;
    });
    require(item!=voices_.end(),"invalid_voice_recipe");
    return *item;
}
void BlockEngine::validate(const Block& b) const {
    require(b.speed_milli>=500 && b.speed_milli<=2500 && identifier(b.preparation_revision) && b.emotion_recipe==recipe(),
            "invalid_prepared_config");
    (void)exact_join(b);
    require(!b.pieces.back().sentence_end,"final_sentence_pause");
    bool saw_primary_offline = false;
    bool saw_adaptive_offline = false;
    std::string_view first_primary_voice;
    for(const auto& s:b.pieces) {
        const auto& matched = voice(s);
        if (offline_mode_) {
            if (s.recipe == matched.adaptive_offline_recipe) {
                saw_adaptive_offline = true;
            } else {
                saw_primary_offline = true;
                if (first_primary_voice.empty()) first_primary_voice = matched.id;
                require(matched.id == first_primary_voice, "invalid_voice_recipe");
            }
            require(!(saw_primary_offline && saw_adaptive_offline), "invalid_voice_recipe");
        }
        bool saw=false;
        UChar32 first=-1,last=-1;
        unsigned points=0;
        for(int32_t i=0;i<static_cast<int32_t>(s.text.size());) {
            UChar32 cp; U8_NEXT(s.text.data(),i,static_cast<int32_t>(s.text.size()),cp);
            require(++points<=2000,"segment_codepoint_cap");
            require(cp>=32||cp==u'\n'||cp==u'\r'||cp==u'\t',"invalid_prepared_text");
            if(first<0) first=cp;
            last=cp;
            if(!u_isWhitespace(cp)&&!u_isJavaSpaceChar(cp)) saw=true;
        }
        require(saw&&!u_isWhitespace(first)&&!u_isWhitespace(last)&&!u_isJavaSpaceChar(first)&&
                !u_isJavaSpaceChar(last)&&!frontend::has_literal_digits(s.text),"invalid_prepared_text");
    }
}
void BlockEngine::check_input(const Block& b) const { validate(b); (void)classifier_.tokens(exact_join(b)); }
Decision BlockEngine::plan(const Block& b,Access access,Clock::time_point deadline,const Stop& stop) {
    validate(b);
    const auto joined=exact_join(b);
    return choose(b,joined,classifier_.run(joined,access,deadline,stop));
}
void BlockEngine::render(const Block& b,const Decision& d,const Stop& stop,const SpeechModel::Emit& emit) {
    validate(b);
    require(d.input==block_input(b)&&d.joined==sha256(exact_join(b))&&d.output==decision_digest(d)&&
        d.speed_milli>=500&&d.speed_milli<=2500&&std::ranges::find(pauses,d.pause_ms)!=pauses.end(),"invalid_pacing_receipt");
    for(const auto& seg:b.pieces) {
        if(stop()) throw BlockError("emotion_cancelled");
        bool sent=false, failed=false;
        synth_.render_prepared_no_implicit_pause(seg.text,d.speed_milli/1000.0f,[&]{return stop()||failed;},[&](auto samples){
            if(stop() || !emit(samples)) {failed=true;return false;} sent=true;return true;
        },voice(seg).preset);
        require(!stop()&&!failed,"emotion_cancelled");
        require(sent,"empty_paced_segment");
        if(seg.sentence_end) {
            constexpr std::array<std::int16_t,emotion_rate*250/1000> silence{};
            require(emit(std::span(silence).first(emotion_rate*d.pause_ms/1000)),"emotion_cancelled");
        }
    }
}
} // namespace holos::research
