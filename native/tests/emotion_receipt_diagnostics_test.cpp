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
    holos::Jobs jobs(engine, timings);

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
    holos::Jobs jobs(engine, {}, fake_clock);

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

int main() {
    try {
        run_emotion_receipt_failure_diagnostics();
        run_s137_paced_save_retry_after_expiry();
        std::cout << "Emotion receipt diagnostics contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
