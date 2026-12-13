#pragma once
#include "emotion_block.hpp"
#include <algorithm>
#include <nlohmann/json.hpp>
#include <set>

namespace holos::research {
using Json=nlohmann::json;
inline constexpr std::size_t emotion_http_max=16384, emotion_ready_max=64*1024, emotion_job_chapter_cap=16;
inline constexpr std::array<Voice,2> experiment_voices{{
    {"holos-uk", "holos-fp32-speaker84-r4", "holos-fp32-speaker84-r4",
     "holos-fp32-speaker84-r4-vt135", HolosPreset::speaker84},
    {"holos-uk-speaker43", "holos-fp32-speaker43-r4", "holos-fp32-speaker43-r4",
     "holos-fp32-speaker43-r4-vt135", HolosPreset::speaker43}
}};
inline Json emotion_descriptor(std::string_view recipe,bool local) {
    Json voices=Json::array();
    for(const auto& v:experiment_voices)
        voices.push_back({{"voice",v.id},{"recipe",v.recipe},
                          {"offlineRecipe",v.offline_recipe},
                          {"adaptiveOfflineRecipe",v.adaptive_offline_recipe},
                          {"speaker",v.preset==HolosPreset::speaker84?84:43},
                          {"backend","ort-cpu"}});
    Json value{{"emotionPreparedBlockVersion",emotion_prepared_block_version},{"option",emotion_option},
               {"emotionRecipe",recipe},{"textMode",emotion_mode},{"sampleRate",emotion_rate},
               {"format","pcm_s16le"},{"channels",1},{"voiceTransitionPauseMs",emotion_voice_transition_pause_ms},
               {"maxTokensIncludingSpecials",emotion_token_cap},
               {"maxSegmentsPerBlock",emotion_segment_cap},{"maxLiveRequestBytes",emotion_http_max},
               {"maxJobBlocks",emotion_job_block_cap},{"maxJobChapters",emotion_job_chapter_cap},
               {"maxJobRequestBytes",2*1024*1024},{"maxReadyReceiptBytes",emotion_ready_max},
               {"voices",std::move(voices)}};
    if(local) {
        value["profile"]="operator-local-f16-v2";
        value["scope"]="reader-prepared-block";
        value["modelPrecision"]="float16";
        value["qualityLimitations"]={"anger","disgust","surprise"};
    } else value["experimental"]=true;
    return value;
}
struct EmotionExperiment {
    std::shared_ptr<SpeechModel> live_model,save_model;
    std::unique_ptr<PacingClassifier> classifier;
    BlockEngine live,save;
    const std::function<bool()> resource_guard;
    EmotionExperiment(std::shared_ptr<SpeechModel> play,std::shared_ptr<SpeechModel> offline,
                      const std::filesystem::path& graph,const std::filesystem::path& tokenizer,
                      const std::filesystem::path& runtime,std::function<bool()> guard={})
       :EmotionExperiment(std::move(play),std::move(offline),std::make_unique<EmotionClassifier>(graph,tokenizer,runtime),
                          std::move(guard)) {}
    bool local() const noexcept { return static_cast<bool>(resource_guard); }
    bool available() const noexcept {
        try { return !local() || resource_guard(); } catch(...) { return false; }
    }
    void verify_local_startup() {
        if (!local() || !available()) throw BlockError("emotion_local_resource_guard_not_ready");
        const auto never=[] {return false;};
        const auto probe=[&](std::string_view text,std::uint32_t expected_pause) {
            Block b;b.speed_milli=1150;
            const auto decision=choose(b,text,classifier->run(text,Access::live,
                Clock::now()+std::chrono::seconds(2),never));
            if(decision.pause_ms!=expected_pause)
                throw BlockError("emotion_local_startup_decision_mismatch");
        };
        probe("Я так раділа, коли побачила твоє ім'я в списку переможців!",160);
        probe("На столі лежали три зошити, а біля них стояла склянка води.",180);
        if (!available()) throw BlockError("emotion_local_resource_guard_not_ready");
    }
private:
    EmotionExperiment(std::shared_ptr<SpeechModel> play,std::shared_ptr<SpeechModel> offline,
                      std::unique_ptr<PacingClassifier> selected,std::function<bool()> guard)
       :live_model(std::move(play)),save_model(std::move(offline)),classifier(std::move(selected)),
        live(*classifier,*live_model,experiment_voices,false),save(*classifier,*save_model,experiment_voices,true),
        resource_guard(std::move(guard)) {}
};
inline void enforce(bool ok,const char* error) { if(!ok)throw BlockError(error); }
inline void shape(const Json& j,std::initializer_list<std::string_view> keys) {
    enforce(j.is_object()&&j.size()==keys.size(),"emotion_invalid_payload");
    for(auto k:keys) enforce(j.contains(k),"emotion_invalid_payload");
}
inline std::uint32_t unsigned_field(const Json& v,std::uint32_t max=INT32_MAX) {
    enforce(v.is_number_unsigned()&&v.get<std::uint64_t>()<=max,"emotion_invalid_integer");
    return v.get<std::uint32_t>();
}
inline Digest from_hex(std::string_view value) {
    enforce(value.size()==64,"emotion_invalid_digest");
    const auto nibble=[](char c)->int {
        if(c>='0'&&c<='9')return c-'0';
        if(c>='a'&&c<='f')return c-'a'+10;
        throw BlockError("emotion_invalid_digest");
    };
    Digest d;
    for(std::size_t i=0;i<32;++i) d.bytes[i]=(nibble(value[2*i])<<4)|nibble(value[2*i+1]);
    return d;
}
inline Block block_config(const Json& j,const BlockEngine& engine) {
    enforce(unsigned_field(j.at("emotionPreparedBlockVersion"),emotion_prepared_block_version)==emotion_prepared_block_version,"emotion_version");
    enforce(j.at("textMode")==emotion_mode,"emotion_prepared_required");
    enforce(j.at("emotionRecipe")==engine.recipe(),"emotion_recipe_changed");
    const auto speed=unsigned_field(j.at("baseSpeedMilli"),2500);
    enforce(speed>=500,"emotion_invalid_speed");
    Block b;b.speed_milli=speed;
    b.preparation_revision=j.at("preparationRevision").get<std::string>();
    b.emotion_recipe=engine.recipe();
    return b;
}
inline std::vector<Segment> block_pieces(const Json& list) {
    enforce(list.is_array()&&!list.empty()&&list.size()<=emotion_segment_cap,"emotion_segment_cap");
    std::vector<Segment> result;
    for(const auto& p:list) {
        shape(p,{"text","voice","recipe","sentenceEnd"});
        result.push_back({p.at("text").get<std::string>(),p.at("voice").get<std::string>(),
                          p.at("recipe").get<std::string>(),p.at("sentenceEnd").get<bool>()});
    }
    return result;
}
inline Json strict_parse(std::string_view raw) {
    std::vector<std::set<std::string>> keys;
    return Json::parse(raw,[&](int depth,Json::parse_event_t event,Json& value) {
        using E=Json::parse_event_t;
        enforce(depth<=9,"emotion_invalid_depth");
        if(event==E::object_start) keys.emplace_back();
        if(event==E::key) enforce(keys.back().insert(value.get<std::string>()).second,"emotion_duplicate_key");
        if(event==E::object_end) keys.pop_back();
        return true;
    });
}
inline Block parse_live(std::string_view raw,const BlockEngine& engine) {
    auto j=strict_parse(raw);
    shape(j,{"emotionPreparedBlockVersion","textMode","preparationRevision","emotionRecipe",
             "baseSpeedMilli","chapter","block","segments"});
    auto b=block_config(j,engine);
    b.chapter=unsigned_field(j.at("chapter"));
    b.id=unsigned_field(j.at("block"));
    b.pieces=block_pieces(j.at("segments"));
    engine.check_input(b);
    return b;
}
inline Json decision_fields(const Block& b,const Decision& d) {
    return {{"chapter",b.chapter},{"block",b.id},{"blockInputSha256",d.input.hex()},
            {"joinedTextSha256",d.joined.hex()},{"blockDecisionSha256",d.output.hex()},
            {"effectiveSpeedMilli",d.speed_milli},{"sentencePauseMs",d.pause_ms}};
}
struct PacingJob {
    std::shared_ptr<EmotionExperiment> profile;
    std::vector<Block> blocks;
    std::vector<Decision> decisions;
    Digest input_plan,request_sha;
    std::string recipe;
    std::uint32_t base_speed_milli=0;
    Json terminal;
    virtual ~PacingJob() = default;
    // Mutable members below are confined to the existing worker. Terminal is read only after READY under lock.
    virtual void render(int chapter,int id,const Stop& stop,const SpeechModel::Emit& emit) {
        const auto pos=decisions.size();
        enforce(pos<blocks.size()&&blocks[pos].chapter==static_cast<unsigned>(chapter)&&
                blocks[pos].id==static_cast<unsigned>(id),"emotion_block_order");
        const auto& b=blocks[pos];
        enforce(profile->available(),"emotion_local_resource_guard_not_ready");
        auto d=profile->save.plan(b,Access::save,Clock::now()+std::chrono::seconds(2),stop);
        profile->save.render(b,d,stop,emit);
        enforce(!stop(),"emotion_cancelled");
        decisions.push_back(std::move(d));
    }
    void identity(Json& receipt) const {
        receipt["emotionPreparedBlockVersion"]=emotion_prepared_block_version;
        receipt["emotionRecipe"]=recipe;
        receipt["baseSpeedMilli"]=base_speed_milli;
        receipt["sampleRate"]=emotion_rate;
        receipt["pacingInputPlanSha256"]=input_plan.hex();
    }
};
inline std::shared_ptr<PacingJob> parse_save(const Json& j,std::string_view raw,
                                            const std::shared_ptr<EmotionExperiment>& profile) {
    shape(j,{"config","chapters"});
    auto result=std::make_shared<PacingJob>();
    result->profile=profile;
    result->request_sha=sha256(raw);
    const auto& config=j.at("config");
    shape(config,{"emotionPreparedBlockVersion","textMode","preparationRevision","emotionRecipe",
                  "baseSpeedMilli","pacingInputPlanSha256"});
    auto b=block_config(config,profile->save);
    result->recipe=b.emotion_recipe;result->base_speed_milli=b.speed_milli;
    const auto& chapters=j.at("chapters");
    enforce(chapters.is_array()&&!chapters.empty()&&chapters.size()<=emotion_job_chapter_cap,"emotion_chapter_cap");
    std::vector<Digest> digests;
    for(const auto& chapter:chapters) {
        shape(chapter,{"id","blocks"});
        b.chapter=unsigned_field(chapter.at("id"));
        if(!result->blocks.empty()) enforce(result->blocks.back().chapter<b.chapter,"emotion_chapter_order");
        const auto& ordered=chapter.at("blocks");
        enforce(ordered.is_array()&&!ordered.empty()&&ordered.size()<=emotion_job_block_cap,"emotion_block_cap");
        for(const auto& row:ordered) {
            enforce(result->blocks.size()<emotion_job_block_cap,"emotion_block_cap");
            shape(row,{"id","segments"});
            b.id=unsigned_field(row.at("id"));
            if(!result->blocks.empty()&&result->blocks.back().chapter==b.chapter)
                enforce(result->blocks.back().id<b.id,"emotion_block_order");
            b.pieces=block_pieces(row.at("segments"));
            // Also bound serialized block metadata; avoid admission for anything that can't be delivered in its live shape.
            auto serialized=row.dump().size()+config.dump().size();
            enforce(serialized<=emotion_http_max,"emotion_block_bytes");
            profile->save.check_input(b);
            digests.push_back(block_input(b));
            result->blocks.push_back(b);
        }
    }
    result->input_plan=ordered_plan("holos-emotion-plan-input-v1\n",result->blocks,digests);
    enforce(from_hex(config.at("pacingInputPlanSha256").get_ref<const std::string&>())==result->input_plan,
            "emotion_input_plan_mismatch");
    return result;
}
inline std::string wire_receipt_headers(const Block& b,const Decision& d,const Digest& request) {
    return std::string{"X-Holos-Request-SHA256: "}+request.hex()+"\r\nX-Holos-Emotion-Recipe: "+b.emotion_recipe+
        "\r\nX-Holos-Emotion-Version: "+std::to_string(emotion_prepared_block_version)+"\r\nX-Holos-Emotion-Block-Input-SHA256: "+d.input.hex()+
        "\r\nX-Holos-Emotion-Joined-Text-SHA256: "+d.joined.hex()+
        "\r\nX-Holos-Emotion-Block-Decision-SHA256: "+d.output.hex()+
        "\r\nX-Holos-Emotion-Speed-Milli: "+std::to_string(d.speed_milli)+
        "\r\nX-Holos-Emotion-Sentence-Pause-MS: "+std::to_string(d.pause_ms)+
        "\r\nX-Holos-Text-Mode: "+std::string(emotion_mode)+"\r\n";
}
struct ArtifactTranscript {
    std::string_view name;
    std::uint64_t bytes=0;
    Digest sha;
};
inline void append_u32(std::string& raw,std::uint32_t value) {
    for(int i=24;i>=0;i-=8) raw.push_back(static_cast<char>(value>>i));
}
inline Digest chapter_receipt(std::uint32_t chapter,std::span<const ArtifactTranscript> artifacts) {
    enforce(artifacts.size()==3,"emotion_artifact_shape");
    std::string transcript="holos-emotion-chapter-artifact-v1\n";
    append_u32(transcript,chapter);append_u32(transcript,emotion_rate);
    append_u32(transcript,artifacts.size());
    for(const auto& a:artifacts) {
        enforce(a.bytes>0&&a.bytes<=UINT32_MAX,"emotion_artifact_size");
        append_u32(transcript,a.name.size());transcript.append(a.name);
        append_u32(transcript,static_cast<std::uint32_t>(a.bytes));
        transcript.append(reinterpret_cast<const char*>(a.sha.bytes.data()),a.sha.bytes.size());
    }
    return sha256(transcript);
}
}
