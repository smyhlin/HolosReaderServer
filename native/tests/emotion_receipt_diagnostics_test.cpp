#include "jobs.hpp"
#include <array>
#include <chrono>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

class StubEngine final : public holos::Engine {
public:
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        std::array<std::int16_t, 32> samples{};
        samples[0] = 42;
        return sink.send(samples) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

void check_bounded_labels(const nlohmann::json& snapshot) {
    static const std::set<std::string> ops = {"play", "save"};
    static const std::set<std::string> outcomes = {
        "completed", "cancelled", "failed", "delivery_failed",
        "no_speech", "rejected_busy", "rejected_queue_full"
    };
    static const std::set<std::string> synth_statuses = {
        "succeeded", "failed", "cancelled", "no_speech", "not_started"
    };
    static const std::set<std::string> delivery_statuses = {
        "succeeded", "failed", "not_started"
    };
    for (const auto& ev : snapshot.at("events")) {
        require(ops.count(ev.at("operation").get<std::string>()) == 1, "unbounded operation label");
        require(outcomes.count(ev.at("outcome").get<std::string>()) == 1, "unbounded outcome label");
        require(synth_statuses.count(ev.at("synthesisStatus").get<std::string>()) == 1, "unbounded synthesisStatus");
        require(delivery_statuses.count(ev.at("deliveryStatus").get<std::string>()) == 1, "unbounded deliveryStatus");
    }
}

void run_emotion_receipt_failure_diagnostics() {
    auto engine = std::make_shared<StubEngine>();
    auto timings = std::make_shared<holos::TimingDiagnostics>();
    holos::Jobs jobs(timings);

    // Subclass PacingJob so block 1 renders valid PCM and publishes the chapter, while
    // finish_pacing() fails with emotion_partial_plan (decisions.size() != blocks.size()).
    struct FailingReceiptPacingJob final : holos::research::PacingJob {
        void render(int, int, const holos::research::Stop&,
                    const holos::SpeechModel::Emit& emit) override {
            std::array<std::int16_t, 32> pcm{};
            pcm[0] = 100;
            emit(pcm);
        }
    };
    auto pacing = std::make_shared<FailingReceiptPacingJob>();
    holos::research::Block b1;
    b1.chapter = 1;
    b1.id = 1;
    b1.speed_milli = 1000;
    b1.emotion_recipe = "emotion-test-recipe";
    b1.preparation_revision = "rev-1";
    pacing->blocks = {b1};

    holos::Segment seg{"SECRET_EMOTION_TEXT", engine};
    holos::Block block{1, {std::move(seg)}};
    holos::Chapter chapter{1, {std::move(block)}, {}};
    std::string id;
    {
        std::lock_guard lock(jobs.mutex);
        id = jobs.create({std::move(chapter)}, false, 1.0, true,
                         "emotion-fail-id", "fp-emotion-fail", "r1", "",
                         engine->rate(), false, false, pacing, {});
        require(!id.empty(), "create emotion job");
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    std::string final_state;
    std::string_view final_failure;
    size_t final_completed = 999;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(jobs.mutex);
            auto job = jobs.lookup(id);
            require(job != nullptr, "job lookup");
            if (job->state != "queued" && job->state != "rendering") {
                final_state = job->state;
                final_failure = job->failure;
                final_completed = job->completed_chapters;
                break;
            }
        }
        std::this_thread::sleep_for(2ms);
    }

    require(final_state == "failed", "emotion receipt failure must end in state=failed, got " + final_state);
    require(final_failure == "emotion_receipt_failed", "expected emotion_receipt_failed");
    require(final_completed == 0, "emotion receipt failure must not expose completed chapters");

    const auto snap = timings->snapshot(0, 0);
    const auto raw = snap.dump();
    check_bounded_labels(snap);
    require(raw.find("SECRET_EMOTION_TEXT") == std::string::npos, "leaked text");
    require(raw.find("emotion-fail-id") == std::string::npos, "leaked job id");
    require(raw.find("holos-uk") == std::string::npos, "leaked voice id");

    const auto& events = snap.at("events");
    require(events.size() == 1, "emotion receipt failure must record exactly one timing event");
    const auto& ev = events[0];
    require(ev.at("operation") == "save", "event op must be save");
    require(ev.at("outcome") == "failed", "event outcome must be failed (never completed/ready)");
    require(ev.at("synthesisStatus") == "succeeded", "synthesis succeeded before receipt failure");
    require(ev.at("deliveryStatus") == "failed", "receipt/delivery failed");
}

void run_s137_paced_save_retry_after_expiry() {
    const auto base = holos::Jobs::Clock::now();
    std::atomic<std::int64_t> offset_sec{0};
    auto fake_clock = [&]() { return base + std::chrono::seconds(offset_sec.load(std::memory_order_acquire)); };

    auto engine = std::make_shared<StubEngine>();
    holos::Jobs jobs({}, fake_clock);

    struct ValidPacingJob final : holos::research::PacingJob {
        void render(int, int, const holos::research::Stop&,
                    const holos::SpeechModel::Emit& emit) override {
            std::array<std::int16_t, 64> pcm{};
            for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<std::int16_t>(i + 1);
            emit(pcm);
        }
    };
    auto pacing = std::make_shared<ValidPacingJob>();
    holos::research::Block b1;
    b1.chapter = 1;
    b1.id = 1;
    b1.speed_milli = 1000;
    b1.emotion_recipe = "emotion-test-recipe";
    b1.preparation_revision = "rev-1";
    b1.pieces = {{"Привіт.", "holos-uk", "r1", true}};
    pacing->blocks = {b1};
    pacing->decisions = {holos::research::choose(b1, holos::research::exact_join(b1), holos::research::Logits{})};

    holos::Segment seg{"Привіт.", engine};
    holos::Block block{1, {std::move(seg)}};
    holos::Chapter chapter{1, {std::move(block)}, {}};
    std::string id;
    {
        std::lock_guard lock(jobs.mutex);
        id = jobs.create({std::move(chapter)}, false, 1.0, true,
                         "paced-s137-id", "fp-paced-s137", "r1", "",
                         engine->rate(), false, false, pacing, {});
        require(!id.empty(), "create paced s137 job");
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(jobs.mutex);
            auto job = jobs.lookup(id);
            if (job && job->state == "ready") break;
        }
        std::this_thread::sleep_for(2ms);
    }

    holos::Artifact wav_meta, ready_meta;
    std::filesystem::path job_dir;
    {
        offset_sec.store(13 * 60, std::memory_order_release);
        std::lock_guard lock(jobs.mutex);
        auto job = jobs.lookup(id);
        require(job != nullptr && job->state == "ready", "paced job ready at +13m");
        wav_meta = job->chapters[0].artifacts[0];
        ready_meta = job->chapters[0].artifacts[2];
        job_dir = job->dir;
        auto lease = jobs.admit_download(job);
        offset_sec.store(16 * 60, std::memory_order_release);
        lease.release();
    }

    offset_sec.store(18 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        auto job = jobs.lookup(id);
        require(job != nullptr && job->state == "ready", "paced job retryable after nominal 15m expiry");
        require(job->chapters[0].artifacts[0].sha256 == wav_meta.sha256 &&
                job->chapters[0].artifacts[2].sha256 == ready_meta.sha256,
                "paced job artifacts unchanged on retry");
        require(job->pacing && job->pacing->terminal.contains("finalReceiptSha256"),
                "paced terminal receipts preserved on retry");
    }

    offset_sec.store(21 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup(id) == nullptr, "paced job purged after 5m retry grace elapses");
    }
    require(!std::filesystem::exists(job_dir), "paced job spool dir deleted after grace exhaustion");
}

} // namespace

void run_s166_f16_v2_recipe_and_descriptor_contract() {
    using namespace holos::research;

    const std::string recipe = profile_recipe(experiment_voices);
    require(recipe.starts_with("emotion-block-f16-v2-"), "S166 profile_recipe uses v2 prefix");
    require(recipe.size() == std::string_view("emotion-block-f16-v2-").size() + 64,
            "S166 profile_recipe has 64-hex SHA-256");

    // Descriptor advertises v2, operator-local-f16-v2, r4 live/offline, r4-vt135 adaptiveOffline, and speaker IDs.
    const auto desc = emotion_descriptor(recipe, true);
    require(desc.at("emotionPreparedBlockVersion") == 2, "S166 descriptor version is 2");
    require(desc.at("option") == "emotion-pacing-f16-block-v2", "S166 descriptor option is v2");
    require(desc.at("profile") == "operator-local-f16-v2", "S166 descriptor local profile is v2");
    require(desc.at("emotionRecipe") == recipe, "S166 descriptor echoes emotionRecipe");
    require(desc.at("voiceTransitionPauseMs") == 135, "S166 descriptor advertises voiceTransitionPauseMs=135");
    const auto& voices = desc.at("voices");
    require(voices.size() == 2, "S166 descriptor has 2 voices");
    require(voices[0].at("voice") == "holos-uk" &&
            voices[0].at("recipe") == "holos-fp32-speaker84-r4" &&
            voices[0].at("offlineRecipe") == "holos-fp32-speaker84-r4" &&
            voices[0].at("adaptiveOfflineRecipe") == "holos-fp32-speaker84-r4-vt135" &&
            voices[0].at("speaker") == 84,
            "S166 voice[0] speaker84 r4 + -vt135");
    require(voices[1].at("voice") == "holos-uk-speaker43" &&
            voices[1].at("recipe") == "holos-fp32-speaker43-r4" &&
            voices[1].at("offlineRecipe") == "holos-fp32-speaker43-r4" &&
            voices[1].at("adaptiveOfflineRecipe") == "holos-fp32-speaker43-r4-vt135" &&
            voices[1].at("speaker") == 43,
            "S166 voice[1] speaker43 r4 + -vt135");

    // Sensitivity: changing speaker preset or recipe changes profile_recipe; mismatched -vt135 throws.
    auto swapped_speaker = experiment_voices;
    swapped_speaker[0].preset = holos::HolosPreset::speaker43;
    swapped_speaker[1].preset = holos::HolosPreset::speaker84;
    require(profile_recipe(swapped_speaker) != recipe, "S166 profile_recipe binds speaker preset");

    bool threw_vt = false;
    try {
        auto bad_vt = experiment_voices;
        bad_vt[0].adaptive_offline_recipe = "holos-fp32-speaker84-r4";
        (void)profile_recipe(bad_vt);
    } catch (const BlockError&) {
        threw_vt = true;
    }
    require(threw_vt, "S166 profile_recipe rejects missing -vt135 adaptive offline tag");

    // Live vs Save BlockEngine validation (no synth invocation needed for check_input/parse_live).
    struct StubClassifier final : PacingClassifier {
        std::vector<std::int64_t> tokens(std::string_view) const override { return {1, 2, 3}; }
        Logits run(std::string_view, Access, Clock::time_point, const Stop&) override { return {}; }
    } clf;
    alignas(holos::SpeechModel) std::byte dummy_synth_storage[sizeof(holos::SpeechModel)]{};
    auto& dummy_synth = *reinterpret_cast<holos::SpeechModel*>(dummy_synth_storage);
    BlockEngine live_eng(clf, dummy_synth, experiment_voices, false);
    BlockEngine save_eng(clf, dummy_synth, experiment_voices, true);

    const auto make_live_req = [&](int ver, std::string_view v, std::string_view r) {
        return nlohmann::json{
            {"emotionPreparedBlockVersion", ver},
            {"textMode", "reader-prepared-v1"},
            {"preparationRevision", "rev-1"},
            {"emotionRecipe", recipe},
            {"baseSpeedMilli", 1000},
            {"chapter", 1},
            {"block", 1},
            {"segments", nlohmann::json::array({{
                {"text", "Привіт."}, {"voice", v}, {"recipe", r}, {"sentenceEnd", false}
            }})}
        }.dump();
    };

    // Live accepts r4 for both speakers.
    (void)parse_live(make_live_req(2, "holos-uk", "holos-fp32-speaker84-r4"), live_eng);
    (void)parse_live(make_live_req(2, "holos-uk-speaker43", "holos-fp32-speaker43-r4"), live_eng);

    // Live rejects v1, stale r2, and adaptive offline -vt135.
    for (const auto& bad : {
             make_live_req(1, "holos-uk", "holos-fp32-speaker84-r4"),
             make_live_req(2, "holos-uk", "holos-fp32-speaker84-r2"),
             make_live_req(2, "holos-uk", "holos-fp32-speaker84-r4-vt135"),
             make_live_req(2, "holos-uk", "holos-fp32-speaker43-r4")
         }) {
        bool rejected = false;
        try { (void)parse_live(bad, live_eng); } catch (const BlockError&) { rejected = true; }
        require(rejected, "S166 live rejects v1/r2/-vt135/mismatched speaker");
    }

    // Save accepts primary single-voice r4 AND multi-voice adaptive r4-vt135, rejects r2 & mixed plain+-vt135.
    Block b_primary;
    b_primary.chapter = 1; b_primary.id = 1; b_primary.speed_milli = 1000;
    b_primary.preparation_revision = "rev-1"; b_primary.emotion_recipe = recipe;
    b_primary.pieces = {{"Привіт.", "holos-uk", "holos-fp32-speaker84-r4", false}};
    save_eng.check_input(b_primary);

    Block b_adaptive = b_primary;
    b_adaptive.pieces = {
        {"Привіт.", "holos-uk", "holos-fp32-speaker84-r4-vt135", true},
        {"Вітаю.", "holos-uk-speaker43", "holos-fp32-speaker43-r4-vt135", false}
    };
    save_eng.check_input(b_adaptive);

    Block b_mixed = b_primary;
    b_mixed.pieces = {
        {"Привіт.", "holos-uk", "holos-fp32-speaker84-r4", true},
        {"Вітаю.", "holos-uk-speaker43", "holos-fp32-speaker43-r4-vt135", false}
    };
    bool threw_mixed = false;
    try { save_eng.check_input(b_mixed); } catch (const BlockError&) { threw_mixed = true; }
    require(threw_mixed, "S166 save rejects mixing plain offline recipe with -vt135 adaptive recipe");

    Block b_multi_plain = b_primary;
    b_multi_plain.pieces = {
        {"Привіт.", "holos-uk", "holos-fp32-speaker84-r4", true},
        {"Вітаю.", "holos-uk-speaker43", "holos-fp32-speaker43-r4", false}
    };
    bool threw_multi_plain = false;
    try { save_eng.check_input(b_multi_plain); } catch (const BlockError&) { threw_multi_plain = true; }
    require(threw_multi_plain, "S166 save rejects multi-voice block without -vt135 adaptive offline recipe");

    // Wire receipt header reports X-Holos-Emotion-Version: 2.
    Decision d{};
    const auto hdr = wire_receipt_headers(b_primary, d, sha256("req"));
    require(hdr.find("X-Holos-Emotion-Version: 2\r\n") != std::string::npos,
            "S166 wire receipt header emits X-Holos-Emotion-Version: 2");
}

int main() {
    try {
        run_emotion_receipt_failure_diagnostics();
        run_s137_paced_save_retry_after_expiry();
        run_s166_f16_v2_recipe_and_descriptor_contract();
        std::cout << "Emotion receipt diagnostics contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
