#include "emotion_block.hpp"
#include "chapter.hpp"
#include "holos/ort_cpu.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <iostream>
#include <thread>

using namespace holos::research;
namespace {
using Json=nlohmann::json;
using namespace std::chrono_literals;
constexpr Voice voices[]={{"holos-uk","holos-fp32-speaker84-r2",holos::HolosPreset::speaker84},
                          {"holos-uk-speaker43","holos-fp32-speaker43-r2",holos::HolosPreset::speaker43}};
void check(bool p,const char* why) { if(!p) throw std::runtime_error(why); }
Segment segment(std::string text,int v,bool end) {
    return {std::move(text),std::string(voices[v].id),std::string(voices[v].recipe),end};
}
double ms(Clock::duration d) { return std::chrono::duration<double,std::milli>(d).count(); }
Json decision(const Block& b,const Decision& d){
    return {{"chapter",b.chapter},{"block",b.id},{"blockInputSha256",d.input.hex()},
      {"joinedTextSha256",d.joined.hex()},{"blockDecisionSha256",d.output.hex()},
      {"effectiveSpeedMilli",d.speed_milli},{"sentencePauseMs",d.pause_ms}};
}
std::string pcm_bytes(std::span<const std::int16_t> pcm) {
    std::string raw;raw.reserve(pcm.size()*2);
    for(auto x:pcm) {auto n=static_cast<std::uint16_t>(x);raw.push_back(n&255);raw.push_back(n>>8);}
    return raw;
}
Digest read_hash(const std::filesystem::path& p) {
    std::ifstream in(p,std::ios::binary);
    check(in.is_open(),"read_artifact");
    return sha256(std::string((std::istreambuf_iterator<char>(in)),{}));
}
struct SingleSyntheticJob {
    // This isn't the persistent Gateway job table; it tests the contract before gateway integration.
    Digest accepted;
    std::vector<Decision> decisions;
    Digest receipt;
    bool ready=false;
    bool matches(std::string_view raw) const {return sha256(raw)==accepted;}
};
}

int main(int argc,char** argv) try {
    if(argc!=6) throw std::runtime_error("arguments: graph tokenizer libonnxruntime holosAssets unused-output-dir");
    const auto begin=Clock::now();
    EmotionClassifier classifier(argv[1],argv[2],argv[3]);
    const auto classifier_ms=ms(Clock::now()-begin);
    holos::SpeechModel speech(argv[4],holos::open_ort_cpu(argv[4],argv[3],1),false,false,true);
    BlockEngine engine(classifier,speech,voices);
    const auto none=[]{return false;};
    constexpr auto input_domain="holos-emotion-plan-input-v1\n";
    constexpr auto plan_domain="holos-emotion-plan-decisions-v1\n";
    const std::vector<Block> blocks{
      {0,7,1150,"reader-prepared-test-r1",engine.recipe(),{
        segment("Мені́ було́ ду́же стра́шно.",0,true),
        segment("Я пові́льно відчини́в две́рі.",1,false),
        segment("Там ніхто́ не говори́в.",0,false)}},
      {0,8,1150,"reader-prepared-test-r1",engine.recipe(),{
        segment("Я таки́й ра́дий, що ти прийшо́в!",1,true),
        segment("Наре́шті поба́чили со́нце.",0,false)}}};
    check(classifier.tokens(exact_join(blocks[0])).size()<=emotion_token_cap,"token_cap");
    bool oversize=false;
    try {std::string long_text;for(int i=0;i<130;++i)long_text+="Україна ";(void)classifier.tokens(long_text);}
    catch(const BlockError& e){oversize=std::string_view(e.what())=="token_cap_with_specials";}
    check(oversize,"long_unigram_should_abstain");
    const auto joy=choose(blocks[0],exact_join(blocks[0]),{8,0,0,0,0,0,0});
    const auto sad=choose(blocks[0],exact_join(blocks[0]),{0,0,0,8,0,0,0});
    const auto neutral=choose(blocks[0],exact_join(blocks[0]),{0,0,0,0,0,0,0});
    check(joy.speed_milli==1196&&joy.pause_ms==160,"joy_round");
    check(sad.speed_milli==1070&&sad.pause_ms==250,"sad_round");
    check(neutral.speed_milli==1150&&neutral.pause_ms==180,"completed_neutral");
    bool stale=false, bad=false, raw=false, terminal=false;
    auto invalid=blocks[0];invalid.emotion_recipe="stale";
    try {(void)engine.plan(invalid,Access::live,Clock::now()+2s,none);}catch(const BlockError&){stale=true;}
    invalid=blocks[0];invalid.pieces[0].recipe=voices[1].recipe;
    try {(void)engine.plan(invalid,Access::live,Clock::now()+2s,none);}catch(const BlockError&){bad=true;}
    invalid=blocks[0];invalid.pieces[0].text="У 2026 році.";
    try {(void)engine.plan(invalid,Access::live,Clock::now()+2s,none);}catch(const BlockError&){raw=true;}
    invalid=blocks[0];invalid.pieces.back().sentence_end=true;
    try {(void)engine.plan(invalid,Access::live,Clock::now()+2s,none);}catch(const BlockError&){terminal=true;}
    check(stale&&bad&&raw&&terminal,"prepared_validation");

    // Use the cancellation callback as a test-only barrier while the worker owns the slot.
    std::atomic<bool> hold{true}, running{false}, first_stop{true};
    std::atomic<bool> leader_expected_cancel{false}, queued_expected_cancel{false};
    std::jthread leader([&]{
        try {
            (void)classifier.run(exact_join(blocks[0]),Access::live,Clock::now()+2s,[&]{
                if(first_stop.exchange(false)) return false;
                running=true;
                while(hold) std::this_thread::sleep_for(1ms);
                return true;
            });
        } catch(const BlockError& e){leader_expected_cancel=std::string_view(e.what())=="emotion_cancelled";}
    });
    const auto queue_started=Clock::now();
    while(!running && Clock::now()<queue_started+1s) std::this_thread::sleep_for(1ms);
    bool busy=false, timed_out=false;
    if(running) {
        try {(void)classifier.run(exact_join(blocks[0]),Access::live,Clock::now()+1s,none);}
        catch(const BlockError& e){busy=std::string_view(e.what())=="emotion_busy";}
        try {(void)classifier.run(exact_join(blocks[0]),Access::save,Clock::now()+20ms,none);}
        catch(const BlockError& e){timed_out=std::string_view(e.what())=="emotion_deadline";}
    }
    hold=false;leader.join();
    if(!(running&&leader_expected_cancel&&busy&&timed_out))
        std::cerr<<"queue probe: holding="<<running<<" cancel="<<leader_expected_cancel
                 <<" busy="<<busy<<" deadline="<<timed_out<<"\n";
    check(running&&leader_expected_cancel&&busy&&timed_out,"bounded_queue_and_cancel");
    const auto queueMs=ms(Clock::now()-queue_started);

    // Build an exact request before inference and ensure a tiny preserved mutation conflicts.
    Json sample=Json::array();
    for(const auto& b:blocks) {
        Json segs=Json::array();
        for(const auto& s:b.pieces) segs.push_back({{"text",s.text},{"voice",s.voice},{"recipe",s.recipe},{"sentenceEnd",s.sentence_end}});
        sample.push_back({{"chapter",b.chapter},{"id",b.id},{"segments",segs}});
    }
    const auto payload=sample.dump();
    SingleSyntheticJob job{sha256(payload)};
    check(job.matches(payload)&&!job.matches(payload+"\n")&&!job.ready,"keyed_exact_acceptance");
    std::vector<Digest> input_digests,decision_digests;
    std::vector<std::vector<std::int16_t>> live_pcm;
    Json receipts=Json::array();
    std::size_t segment_count=0;
    for(const auto& b:blocks) {
        input_digests.push_back(block_input(b));
        auto started=Clock::now();
        const auto d=engine.plan(b,Access::live,started+2s,none);
        const auto plan_ms=ms(Clock::now()-started);
        int punctuation_frames=0;
        std::vector<std::int16_t> pcm;
        double first_ms=0;
        engine.render(b,d,none,[&](auto chunk) {
            if(pcm.empty()) first_ms=ms(Clock::now()-started);
            if(chunk.size()==emotion_rate*d.pause_ms/1000&&std::ranges::all_of(chunk,[](auto s){return s==0;}))
                punctuation_frames+=chunk.size();
            pcm.insert(pcm.end(),chunk.begin(),chunk.end());return true;
        });
        check(!pcm.empty()&&std::ranges::any_of(pcm,[](auto v){return v>100||v<-100;}),"empty_pcm");
        check(punctuation_frames==emotion_rate*d.pause_ms/1000,"exact_pause");
        std::size_t reads=0;
        bool render_cancelled=false;
        try {engine.render(b,d,none,[&](auto){++reads;return false;});}
        catch(const BlockError& e){render_cancelled=std::string_view(e.what())=="emotion_cancelled"&&reads==1;}
        check(render_cancelled,"propagate_pcm_cancel");
        receipts.push_back(decision(b,d));
        receipts.back()["frames"]=pcm.size();
        receipts.back()["semanticPauseFrames"]=punctuation_frames;
        receipts.back()["classificationMs"]=plan_ms;
        receipts.back()["firstPcmMs"]=first_ms;
        receipts.back()["livePcmSha256"]=sha256(pcm_bytes(pcm)).hex();
        live_pcm.push_back(std::move(pcm));
    }

    const auto dir=std::filesystem::path(argv[5]);
    // Plan ALL blocks first. Never hold CLI demo output on partial decisions.
    for(const auto& b:blocks){
        job.decisions.push_back(engine.plan(b,Access::save,Clock::now()+2s,none));
        decision_digests.push_back(job.decisions.back().output);
    }
    holos::ChapterWriter writer(dir,emotion_rate);
    for(std::size_t i=0;i<blocks.size();++i) {
        const auto& b=blocks[i];const auto& d=job.decisions[i];
        writer.begin(b.id);
        std::vector<std::int16_t> saved;
        engine.render(b,d,none,[&](auto chunk) {
            writer.append(chunk);saved.insert(saved.end(),chunk.begin(),chunk.end());return true;
        });
        check(saved==live_pcm[i]&&receipts[i]["blockDecisionSha256"]==d.output.hex(),"live_offline_mismatch");
        writer.finish_block();
    }
    writer.publish();
    const auto input_plan=ordered_plan(input_domain,blocks,input_digests);
    const auto pacing_plan=ordered_plan(plan_domain,blocks,decision_digests);
    const std::array artifacts{read_hash(dir/"chapter.wav"),read_hash(dir/"chapter.wav.idx")};
    job.receipt=final_receipt(job.accepted,input_plan,pacing_plan,artifacts);
    job.ready=true;
    check(job.matches(payload)&&job.ready,"retry_retains_generation");
    const auto changed=final_receipt(sha256(payload+"\n"),input_plan,pacing_plan,artifacts);
    check(changed!=job.receipt,"receipt_bound_accepted_bytes");
    std::cout<<Json({{"abiProfile","native-cpu-f16"},
                     {"researchOnly",true},{"rate",emotion_rate},{"profile",engine.recipe()},
                     {"sessionVerifyLoadMs",classifier_ms},{"blocks",receipts},
                     {"requestSha256",job.accepted.hex()},{"pacingInputPlanSha256",input_plan.hex()},
                     {"pacingPlanSha256",pacing_plan.hex()},{"orderedWavIndexDigests",{artifacts[0].hex(),artifacts[1].hex()}},
                     {"finalReceiptSha256",job.receipt.hex()},{"exactLiveSavePcm",true},
                     {"busyDeadlineCancel",true},{"queueProbeMs",queueMs},{"exactRetryKeyedHarness",true}}).dump(2)<<"\n";
    return 0;
} catch(const std::exception& e) {
    // Only this local test host gets program errors; it never includes request data.
    std::cerr<<e.what()<<"\n";return 1;
}
