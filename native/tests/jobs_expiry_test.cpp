#include "jobs.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;

namespace {

void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

class ControllableEngine final : public holos::Engine {
public:
    std::atomic_bool hold_first{true};
    std::atomic_bool entered_first{false};
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
        if (text == "hold") {
            entered_first.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (hold_first.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                if (sink.cancelled()) return holos::EngineResult::cancelled;
                std::this_thread::sleep_for(2ms);
            }
        }
        std::array<std::int16_t, 64> samples{};
        for (size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<std::int16_t>(i);
        return sink.send(samples) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

std::vector<holos::Chapter> make_chapter(std::shared_ptr<holos::Engine> engine, std::string text) {
    holos::Segment seg{std::move(text), std::move(engine)};
    holos::Block block{1, {std::move(seg)}};
    holos::Chapter chapter{1, {std::move(block)}, {}};
    return {std::move(chapter)};
}

void wait_for_state(holos::Jobs& jobs, const std::string& id, std::string_view expected,
                    std::string_view owner_id = holos::default_single_owner_id) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(jobs.mutex);
            auto job = jobs.lookup(owner_id, id);
            if (job && job->state == expected) return;
        }
        std::this_thread::sleep_for(2ms);
    }
    throw std::runtime_error("timed out waiting for job state " + std::string(expected));
}

void run_fake_clock_expiry() {
    const auto base = holos::Jobs::Clock::now();
    std::atomic<std::int64_t> offset_sec{0};
    auto fake_clock = [&]() { return base + std::chrono::seconds(offset_sec.load(std::memory_order_acquire)); };

    auto engine = std::make_shared<ControllableEngine>();
    holos::Jobs jobs({}, fake_clock);

    // 1. Create an active job that stays in "rendering" while fake clock advances +30 min.
    std::string active_id;
    {
        std::lock_guard lock(jobs.mutex);
        active_id = jobs.create(make_chapter(engine, "hold"), false, 1.0, false,
                                "job-active", "fp-active", "r1", "", engine->rate(), false);
        require(!active_id.empty(), "create active job");
    }
    const auto enter_deadline = std::chrono::steady_clock::now() + 5s;
    while (!engine->entered_first.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < enter_deadline) {
        std::this_thread::sleep_for(2ms);
    }
    require(engine->entered_first.load(std::memory_order_acquire), "active job entered rendering");

    // Fill the remaining 3 slots with queued jobs (total 4 = capacity limit).
    std::vector<std::string> ids = {active_id};
    {
        std::lock_guard lock(jobs.mutex);
        for (int i = 1; i <= 3; ++i) {
            auto id = jobs.create(make_chapter(engine, "ready"), false, 1.0, false,
                                  "job-" + std::to_string(i), "fp-" + std::to_string(i),
                                  "r1", "", engine->rate(), false);
            require(!id.empty(), "create queued job");
            ids.push_back(id);
        }
        // Advance fake clock +30 minutes: active/queued jobs have no ended timestamp, so none may expire.
        offset_sec.store(30 * 60, std::memory_order_release);
        require(jobs.lookup(active_id) != nullptr, "active rendering job must not expire");
        require(jobs.active_job_count() == 4, "all 4 active/queued jobs must remain counted");
        auto rejected = jobs.create(make_chapter(engine, "overflow"), false, 1.0, false,
                                    "job-overflow", "fp-overflow", "r1", "", engine->rate(), false);
        require(rejected.empty(), "capacity must remain full while active jobs have not ended");
    }

    // Release the active job so all 4 jobs complete and become "ready" at t = +30m.
    engine->hold_first.store(false, std::memory_order_release);
    for (const auto& id : ids) wait_for_state(jobs, id, "ready");

    // Admit a download lease on job-1 before expiry.
    holos::Jobs::DownloadLease lease;
    std::filesystem::path leased_dir;
    std::filesystem::path leased_wav;
    uint64_t expected_bytes = 0;
    {
        std::lock_guard lock(jobs.mutex);
        auto j1 = jobs.lookup("job-1");
        require(j1 != nullptr && j1->state == "ready", "job-1 ready");
        lease = jobs.admit_download(j1);
        require(static_cast<bool>(lease), "download lease admitted");
        require(j1->active_downloads.load(std::memory_order_acquire) == 1, "active_downloads refcount == 1");
        leased_dir = j1->dir;
        leased_wav = j1->dir / "1" / "chapter.wav";
        expected_bytes = j1->chapters[0].artifacts[0].bytes;
        require(expected_bytes > 0 && std::filesystem::exists(leased_wav), "leased wav exists");
    }

    // Advance +14 minutes (total +44m; 14m since ended): still within 15m retention.
    offset_sec.store(44 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        for (const auto& id : ids) {
            require(jobs.lookup(id) != nullptr, "job should not expire at +14m");
        }
        auto rejected = jobs.create(make_chapter(engine, "still-full"), false, 1.0, false,
                                    "job-still-full", "fp-still-full", "r1", "", engine->rate(), false);
        require(rejected.empty(), "capacity must remain full at +14m");
    }

    // Advance +1 more minute (total +45m; 15m since ended):
    // - Unconsumed jobs (job-active, job-2, job-3) expire immediately.
    // - job-1 has an active DownloadLease, so it remains lookupable and retryable past 15m (#137).
    offset_sec.store(45 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        for (const auto& id : ids) {
            if (id == "job-1") {
                require(jobs.lookup(id) != nullptr, "leased job-1 must remain available while download active");
            } else {
                require(jobs.lookup(id) == nullptr, "expired unconsumed ready job must return null on lookup");
            }
        }
        require(jobs.active_job_count() == 1, "only leased job-1 remains counted at +15m");
    }

    // Already-admitted download handle must remain safe and readable past expiry!
    require(lease.job()->active_downloads.load(std::memory_order_acquire) == 1, "lease refcount preserved");
    require(std::filesystem::exists(leased_wav), "leased artifact must remain on disk past expiry");
    {
        std::ifstream in(leased_wav, std::ios::binary | std::ios::ate);
        require(static_cast<bool>(in), "open leased artifact");
        require(static_cast<uint64_t>(in.tellg()) == expected_bytes, "leased artifact full size intact");
    }

    // Advance to +46m (16m since ended), then disconnect lease -> job-1 stays retryable for 5m grace.
    offset_sec.store(46 * 60, std::memory_order_release);
    lease.release();
    require(std::filesystem::exists(leased_dir), "job-1 dir retained during post-disconnect retry grace");
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup("job-1") != nullptr, "job-1 lookup succeeds during 5m grace window");
        auto fresh = jobs.create(make_chapter(engine, "fresh"), false, 1.0, false,
                                 "job-fresh", "fp-fresh", "r1", "", engine->rate(), false);
        require(!fresh.empty(), "new job creation succeeds in slots freed by unconsumed expiry");
        jobs.erase("job-fresh", jobs.lookup("job-fresh"));
    }

    // Advance past 5m retry grace (+51m total; 21m since ended, 5m since disconnect): expires & cleans up.
    offset_sec.store(51 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup("job-1") == nullptr, "job-1 must expire once 5m retry grace elapses");
        require(jobs.active_job_count() == 0, "all jobs purged after grace window");
    }
    require(!std::filesystem::exists(leased_dir), "expired job dir cleaned up after grace window exhausted");
}


void run_fake_clock_expiry_while_worker_busy() {
    const auto base = holos::Jobs::Clock::now();
    std::atomic<std::int64_t> offset_sec{0};
    auto fake_clock = [&]() { return base + std::chrono::seconds(offset_sec.load(std::memory_order_acquire)); };

    auto engine = std::make_shared<ControllableEngine>();
    holos::Jobs jobs({}, fake_clock);

    // 1. Complete a terminal ("ready") job at t = 0 and admit a download lease on it.
    std::string done_id;
    {
        std::lock_guard lock(jobs.mutex);
        done_id = jobs.create(make_chapter(engine, "ready"), false, 1.0, false,
                              "job-done", "fp-done", "r1", "", engine->rate(), false);
        require(!done_id.empty(), "create done job");
    }
    wait_for_state(jobs, done_id, "ready");

    holos::Jobs::DownloadLease lease;
    std::filesystem::path leased_dir;
    std::filesystem::path leased_wav;
    uint64_t expected_bytes = 0;
    {
        std::lock_guard lock(jobs.mutex);
        auto jdone = jobs.lookup(done_id);
        require(jdone != nullptr && jdone->state == "ready", "job-done ready");
        lease = jobs.admit_download(jdone);
        require(static_cast<bool>(lease), "download lease admitted on job-done");
        leased_dir = jdone->dir;
        leased_wav = jdone->dir / "1" / "chapter.wav";
        expected_bytes = jdone->chapters[0].artifacts[0].bytes;
        require(expected_bytes > 0 && std::filesystem::exists(leased_wav), "job-done wav exists");
    }

    // 2. Occupy the worker thread with a deliberately long render ("hold") and fill capacity (4/4).
    std::string busy_id;
    {
        std::lock_guard lock(jobs.mutex);
        busy_id = jobs.create(make_chapter(engine, "hold"), false, 1.0, false,
                              "job-busy", "fp-busy", "r1", "", engine->rate(), false);
        require(!busy_id.empty(), "create busy job");
        for (int i = 1; i <= 2; ++i) {
            auto qid = jobs.create(make_chapter(engine, "ready"), false, 1.0, false,
                                   "job-q" + std::to_string(i), "fp-q" + std::to_string(i),
                                   "r1", "", engine->rate(), false);
            require(!qid.empty(), "create queued job while busy");
        }
        require(jobs.active_job_count() == 4, "capacity 4/4 before expiry");
        auto rejected = jobs.create(make_chapter(engine, "overflow"), false, 1.0, false,
                                    "job-overflow-busy", "fp-overflow-busy", "r1", "", engine->rate(), false);
        require(rejected.empty(), "capacity full before expiry while worker is busy");
    }
    const auto enter_deadline = std::chrono::steady_clock::now() + 5s;
    while (!engine->entered_first.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < enter_deadline) {
        std::this_thread::sleep_for(2ms);
    }
    require(engine->entered_first.load(std::memory_order_acquire), "worker occupied by job-busy");

    // 3. While the worker is STILL blocked inside job-busy, advance fake clock past 15m retention.
    //    job-done has an active DownloadLease, so it remains lookupable while active and for 5m grace after release.
    offset_sec.store(15 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup(done_id) != nullptr, "leased job-done remains visible past 15m while download active");
        require(jobs.lookup(busy_id) != nullptr, "active rendering job must remain visible");
        require(jobs.active_job_count() == 4, "leased job-done stays counted while active");
    }

    // 4. Already-admitted download handle on job-done remains readable while worker is still busy.
    require(lease.job()->active_downloads.load(std::memory_order_acquire) == 1, "busy lease refcount preserved");
    require(std::filesystem::exists(leased_wav), "leased wav preserved past expiry while worker busy");
    {
        std::ifstream in(leased_wav, std::ios::binary | std::ios::ate);
        require(static_cast<bool>(in), "open leased wav while worker busy");
        require(static_cast<uint64_t>(in.tellg()) == expected_bytes, "leased wav bytes intact while worker busy");
    }

    // Release lease at +15m, then advance past 5m grace (+20m) while worker is STILL busy -> slot freed & new job admitted!
    lease.release();
    offset_sec.store(20 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup(done_id) == nullptr, "job-done expires after 5m grace while worker busy");
        require(jobs.active_job_count() == 3, "expired job-done frees capacity while worker busy");
        auto admitted = jobs.create(make_chapter(engine, "ready"), false, 1.0, false,
                                    "job-admitted-while-busy", "fp-admitted-while-busy",
                                    "r1", "", engine->rate(), false);
        require(!admitted.empty(), "new job admitted after job-done grace window expires while worker busy");
        require(jobs.active_job_count() == 4, "capacity back to 4/4 after admission");
    }
    require(!std::filesystem::exists(leased_dir), "expired job-done dir removed after grace exhaustion while worker busy");

    // 5. Release worker and verify all remaining jobs complete cleanly.
    engine->hold_first.store(false, std::memory_order_release);
    for (const auto& id : {busy_id, std::string("job-q1"), std::string("job-q2"), std::string("job-admitted-while-busy")}) {
        wait_for_state(jobs, id, "ready");
    }
}

void run_s137_retry_grace_bounds_and_explicit_release() {
    const auto base = holos::Jobs::Clock::now();
    std::atomic<std::int64_t> offset_sec{0};
    auto fake_clock = [&]() { return base + std::chrono::seconds(offset_sec.load(std::memory_order_acquire)); };

    auto engine = std::make_shared<ControllableEngine>();
    engine->hold_first.store(false, std::memory_order_release);
    holos::Jobs jobs({}, fake_clock);

    auto create_ready_job = [&](const std::string& key, const std::string& owner) {
        std::lock_guard lock(jobs.mutex);
        auto id = jobs.create(make_chapter(engine, "retry"), false, 1.0, false,
                              key, "fp-" + key, "r1", "", engine->rate(), false, false, "", "", {}, owner);
        require(!id.empty(), "create " + key);
        return id;
    };

    // 1. Admitted download at +13m runs past nominal 15m expiry, disconnects at +16m, retries at +18m with identical digests.
    const auto retry_id = create_ready_job("s137-retry", "owner-a");
    wait_for_state(jobs, retry_id, "ready", "owner-a");

    holos::Artifact initial_wav, initial_idx, initial_ready;
    std::filesystem::path retry_dir;
    {
        offset_sec.store(13 * 60, std::memory_order_release);
        std::lock_guard lock(jobs.mutex);
        auto job = jobs.lookup("owner-a", retry_id);
        require(job != nullptr, "lookup at +13m");
        initial_wav = job->chapters[0].artifacts[0];
        initial_idx = job->chapters[0].artifacts[1];
        initial_ready = job->chapters[0].artifacts[2];
        retry_dir = job->dir;
        auto lease1 = jobs.admit_download(job);
        offset_sec.store(16 * 60, std::memory_order_release);
        lease1.release();
    }

    offset_sec.store(18 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        // Cross-owner lookup must still be denied during grace.
        require(jobs.lookup("owner-b", retry_id) == nullptr, "s137 owner isolation preserved in grace window");
        auto job = jobs.lookup("owner-a", retry_id);
        require(job != nullptr, "s137 lookup succeeds at +18m (2m after disconnect)");
        require(job->chapters[0].artifacts[0].bytes == initial_wav.bytes &&
                job->chapters[0].artifacts[0].sha256 == initial_wav.sha256 &&
                job->chapters[0].artifacts[1].sha256 == initial_idx.sha256 &&
                job->chapters[0].artifacts[2].sha256 == initial_ready.sha256,
                "s137 immutable artifact receipts preserved on retry");
        auto lease2 = jobs.admit_download(job);
        offset_sec.store(19 * 60, std::memory_order_release);
        lease2.release();
    }

    // Within 5m of second disconnect (+19m + 4m = +23m): still present; at +24m (5m elapsed): purged!
    offset_sec.store(23 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup("owner-a", retry_id) != nullptr, "s137 still retryable at +4m after last disconnect");
    }
    offset_sec.store(24 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup("owner-a", retry_id) == nullptr, "s137 purged once 5m retry grace exhausted");
    }
    require(!std::filesystem::exists(retry_dir), "s137 spool dir deleted after grace exhaustion");

    // 2. Repeated retry attempts cannot extend retention past max_retry_retention (45m).
    offset_sec.store(0, std::memory_order_release);
    const auto bounded_id = create_ready_job("s137-bounded", "owner-a");
    wait_for_state(jobs, bounded_id, "ready", "owner-a");
    std::filesystem::path bounded_dir;
    {
        std::lock_guard lock(jobs.mutex);
        auto j = jobs.lookup("owner-a", bounded_id);
        require(j != nullptr, "bounded job ready");
        bounded_dir = j->dir;
    }
    for (std::int64_t m = 13; m <= 41; m += 4) {
        offset_sec.store(m * 60, std::memory_order_release);
        std::lock_guard lock(jobs.mutex);
        auto j = jobs.lookup("owner-a", bounded_id);
        require(j != nullptr, "bounded retry kept alive before hard cap");
        auto l = jobs.admit_download(j);
        offset_sec.store((m + 1) * 60, std::memory_order_release);
        l.release();
    }
    // Last disconnect was at +42m (+5m would be +47m), but hard cap at +45m reclaims immediately!
    offset_sec.store(45 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        require(jobs.lookup("owner-a", bounded_id) == nullptr, "s137 hard max_retry_retention (45m) enforced");
    }
    require(!std::filesystem::exists(bounded_dir), "s137 bounded dir cleaned up at 45m hard cap");

    // 3. Explicit release during grace window immediately deletes job & artifacts.
    offset_sec.store(0, std::memory_order_release);
    const auto rel_id = create_ready_job("s137-explicit-release", "owner-a");
    wait_for_state(jobs, rel_id, "ready", "owner-a");
    std::filesystem::path rel_dir;
    {
        offset_sec.store(14 * 60, std::memory_order_release);
        std::lock_guard lock(jobs.mutex);
        auto j = jobs.lookup("owner-a", rel_id);
        require(j != nullptr, "rel job ready");
        rel_dir = j->dir;
        auto l = jobs.admit_download(j);
        offset_sec.store(16 * 60, std::memory_order_release);
        l.release();
    }
    offset_sec.store(17 * 60, std::memory_order_release);
    {
        std::lock_guard lock(jobs.mutex);
        auto j = jobs.lookup("owner-a", rel_id);
        require(j != nullptr, "rel job present in grace before explicit erase");
        jobs.erase("owner-a", rel_id, j);
        require(jobs.lookup("owner-a", rel_id) == nullptr, "s137 explicit release removes job immediately");
    }
    require(!std::filesystem::exists(rel_dir), "s137 explicit release removes spool dir immediately");
}

} // namespace


void run_s79_named_owner_timing_generation() {
    auto engine = std::make_shared<ControllableEngine>();
    engine->hold_first.store(false, std::memory_order_release);
    holos::Jobs jobs;

    const std::string fp = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const std::string recipe = "recipe-v1";
    std::string job_id;
    {
        std::lock_guard lock(jobs.mutex);
        job_id = jobs.create(make_chapter(engine, "hello"), false, 1.0, false,
                             "s79-key", fp, recipe, "", engine->rate(), false, false, "", "", {}, "owner-alice");
        require(!job_id.empty(), "s79 create named-owner job");
    }
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard lock(jobs.mutex);
                auto job = jobs.lookup("owner-alice", job_id);
                if (job && job->state == "ready") break;
            }
            std::this_thread::sleep_for(2ms);
        }
    }
    std::filesystem::path sidecar;
    {
        std::lock_guard lock(jobs.mutex);
        auto job = jobs.lookup("owner-alice", job_id);
        require(job != nullptr && job->state == "ready", "s79 lookup owner-alice");
        require(jobs.lookup("owner-bob", job_id) == nullptr, "s79 cross-owner lookup denied");
        sidecar = job->dir / "1" / "chapter.wav.timing.v1.json";
    }
    require(std::filesystem::exists(sidecar), "s79 timing sidecar exists");
    std::ifstream in(sidecar);
    const auto parsed = nlohmann::json::parse(in);
    const std::string expected_gen = holos::sha256_hex_string(recipe + ":" + fp + ":" + job_id).substr(0, 40);
    require(parsed.at("generation").get<std::string>() == expected_gen,
            "s79 named-owner timing generation must match Reader API v1 owner-free formula");
}

void run_s80_chapter_limit_maps_to_output_limit() {
    // Emit 16 MiB chunks until hitting ChapterWriter's 256 MiB chapter cap (well below 1 GiB book cap).
    class BigChunkEngine final : public holos::Engine {
    public:
        std::string_view backend() const noexcept override { return "onnx-test"; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            std::vector<std::int16_t> chunk(8 * 1024 * 1024, 1); // 16 MiB per send
            for (int i = 0; i < 17; ++i) {
                if (!sink.send(chunk)) return holos::EngineResult::cancelled;
            }
            return holos::EngineResult::completed;
        }
    };
    auto engine = std::make_shared<BigChunkEngine>();
    holos::Jobs jobs;
    std::string job_id;
    {
        std::lock_guard lock(jobs.mutex);
        job_id = jobs.create(make_chapter(engine, "huge"), false, 1.0, false,
                             "s80-key", "fp-s80", "r1", "", engine->rate(), false);
        require(!job_id.empty(), "s80 create job");
    }
    wait_for_state(jobs, job_id, "failed");
    std::lock_guard lock(jobs.mutex);
    auto job = jobs.lookup(job_id);
    require(job != nullptr, "s80 job present");
    require(job->failure == "output_limit",
            "s80 chapter PCM cap must map to output_limit, got: " + std::string(job->failure));
    require(!std::filesystem::exists(job->dir / "1" / "chapter.wav.ready"),
            "s80 failed chapter must not publish chapter.wav.ready");
}

void run_s188_pcm_limit_classification() {
    // At 24 kHz mono PCM16, the chapter cap is 256 MiB (134,217,728 frames).
    // 677 blocks of 192,000 speech frames + 6,240 pause frames = 134,208,480 frames,
    // leaving 9,248 frames for the 678th and final block:
    //   - 3,008 speech frames + 6,240 pause frames = exact fit (ready)
    //   - 3,009 speech frames + 6,240 pause frames = 1-frame pause overrun (output_limit)
    //   - 9,249 speech frames = 1-frame speech overrun (output_limit)
    class BoundaryEngine final : public holos::Engine {
        bool catch_exceptions_;
        std::size_t speech_frames_;
    public:
        BoundaryEngine(bool catch_exceptions, std::size_t speech_frames)
            : catch_exceptions_(catch_exceptions), speech_frames_(speech_frames) {}
        std::string_view backend() const noexcept override { return "onnx-test"; }
        holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
            static const std::vector<std::int16_t> full_block(192000, 0);
            static const std::vector<std::int16_t> small_block(64, 1);
            static const std::vector<std::int16_t> final_buf(192000, 0);
            const std::span<const std::int16_t> payload =
                (text == "full")
                    ? std::span<const std::int16_t>(full_block)
                    : (text == "small")
                        ? std::span<const std::int16_t>(small_block)
                        : std::span<const std::int16_t>(final_buf.data(), speech_frames_);
            try {
                if (!sink.send(payload)) return holos::EngineResult::cancelled;
                return holos::EngineResult::completed;
            } catch (...) {
                if (catch_exceptions_) return holos::EngineResult::failed;
                throw;
            }
        }
    };

    auto make_boundary_chapters = [](const std::shared_ptr<holos::Engine>& engine,
                                     std::size_t full_blocks,
                                     bool include_leading_small_chapter) {
        std::vector<holos::Chapter> chapters;
        int chapter_id = 1;
        if (include_leading_small_chapter) {
            holos::Block b{1, {holos::Segment{"small", engine}}};
            chapters.push_back(holos::Chapter{chapter_id++, {std::move(b)}, {}});
        }
        holos::Chapter ch;
        ch.id = chapter_id;
        ch.blocks.reserve(full_blocks + 1);
        for (std::size_t i = 0; i < full_blocks; ++i) {
            ch.blocks.push_back(holos::Block{static_cast<int>(i + 1), {holos::Segment{"full", engine}}});
        }
        ch.blocks.push_back(holos::Block{static_cast<int>(full_blocks + 1), {holos::Segment{"final", engine}}});
        chapters.push_back(std::move(ch));
        return chapters;
    };

    const struct Case {
        const char* name;
        std::size_t final_frames;
        const char* expected_state;
        const char* expected_failure;
    } cases[] = {
        {"exact_fit", 3008, "ready", ""},
        {"pause_overrun_1", 3009, "failed", "output_limit"},
        {"speech_overrun_1", 9249, "failed", "output_limit"},
    };

    auto run_format = [&](bool ogg_opus) {
        const std::string fmt = ogg_opus ? "ogg_opus" : "wav";
        for (bool catch_exc : {false, true}) {
            const std::string mode = catch_exc ? "catching" : "direct";
            for (const auto& c : cases) {
                auto engine = std::make_shared<BoundaryEngine>(catch_exc, c.final_frames);
                holos::Jobs jobs;
                const std::string key = "s188-" + fmt + "-" + mode + "-" + c.name;
                std::string job_id;
                {
                    std::lock_guard lock(jobs.mutex);
                    job_id = jobs.create(make_boundary_chapters(engine, 677, false),
                                         false, 1.0, false, key, "fp-" + key, "r1", "",
                                         engine->rate(), false, ogg_opus);
                    require(!job_id.empty(), key + ": create job");
                }
                const auto deadline = std::chrono::steady_clock::now() + 180s;
                std::string state;
                while (std::chrono::steady_clock::now() < deadline) {
                    {
                        std::lock_guard lock(jobs.mutex);
                        auto job = jobs.lookup(job_id);
                        if (job && (job->state == "ready" || job->state == "failed")) {
                            state = job->state;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(5ms);
                }
                std::lock_guard lock(jobs.mutex);
                auto job = jobs.lookup(job_id);
                require(job != nullptr, key + ": job present");
                require(state == c.expected_state,
                        key + ": expected state " + c.expected_state + ", got " + state);
                require(job->failure == c.expected_failure,
                        key + ": expected failure '" + c.expected_failure + "', got '" + std::string(job->failure) + "'");
                const auto ready_path = job->dir / "1" / "chapter.wav.ready";
                if (std::string_view(c.expected_state) == "ready") {
                    require(std::filesystem::exists(ready_path), key + ": ready marker must exist");
                } else {
                    require(!std::filesystem::exists(ready_path), key + ": failed chapter must not have ready marker");
                }
            }
        }
    };

    run_format(false);
#ifdef HOLOS_OGG_OPUS
    run_format(true);
#endif

    // Batch check: chapter 1 succeeds and remains available when chapter 2 hits output_limit
    // through a Holos-style exception-catching engine.
    for (bool ogg_opus : {false
#ifdef HOLOS_OGG_OPUS
                          , true
#endif
    }) {
        const std::string fmt = ogg_opus ? "ogg_opus" : "wav";
        auto engine = std::make_shared<BoundaryEngine>(true, 9249);
        holos::Jobs jobs;
        const std::string key = "s188-batch-" + fmt;
        std::string job_id;
        {
            std::lock_guard lock(jobs.mutex);
            job_id = jobs.create(make_boundary_chapters(engine, 677, true),
                                 true, 1.0, false, key, "fp-" + key, "r1", "",
                                 engine->rate(), false, ogg_opus);
            require(!job_id.empty(), key + ": create batch job");
        }
        const auto deadline = std::chrono::steady_clock::now() + 180s;
        std::string state;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard lock(jobs.mutex);
                auto job = jobs.lookup(job_id);
                if (job && (job->state == "ready" || job->state == "failed")) {
                    state = job->state;
                    break;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        std::lock_guard lock(jobs.mutex);
        auto job = jobs.lookup(job_id);
        require(job != nullptr && state == "failed", key + ": batch failed on chapter 2");
        require(job->failure == "output_limit",
                key + ": expected output_limit, got " + std::string(job->failure));
        require(job->completed_chapters == 1, key + ": chapter 1 must remain completed");
        require(std::filesystem::exists(job->dir / "1" / "chapter.wav.ready"),
                key + ": chapter 1 ready marker must remain available");
        require(!std::filesystem::exists(job->dir / "2" / "chapter.wav.ready"),
                key + ": failed chapter 2 must have no ready marker");
    }

    // Genuine write error check in an isolated child process using RLIMIT_FSIZE.
    // Chapter 1 (64 speech + 6,240 pause = 12,608 PCM bytes + 44 header = 12,652 bytes) fits under 32 KiB.
    // Chapter 2 (32,768 speech frames = 65,536 bytes) exceeds 32 KiB and triggers EFBIG inside writer.append().
    for (bool catch_exc : {false, true}) {
        const pid_t pid = ::fork();
        require(pid >= 0, "s188 fork for genuine write error test");
        if (pid == 0) {
            try {
                ::signal(SIGXFSZ, SIG_IGN);
                rlimit lim{};
                lim.rlim_cur = 32768;
                lim.rlim_max = 32768;
                if (::setrlimit(RLIMIT_FSIZE, &lim) != 0) _exit(2);

                class DiskFaultEngine final : public holos::Engine {
                    bool catch_exceptions_;
                public:
                    explicit DiskFaultEngine(bool catch_exceptions) : catch_exceptions_(catch_exceptions) {}
                    std::string_view backend() const noexcept override { return "onnx-test"; }
                    holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
                        const std::vector<std::int16_t> samples(text == "small" ? 64 : 32768, 1);
                        try {
                            if (!sink.send(samples)) return holos::EngineResult::cancelled;
                            return holos::EngineResult::completed;
                        } catch (...) {
                            if (catch_exceptions_) return holos::EngineResult::failed;
                            throw;
                        }
                    }
                };

                auto engine = std::make_shared<DiskFaultEngine>(catch_exc);
                holos::Jobs jobs;
                std::vector<holos::Chapter> chapters;
                chapters.push_back(holos::Chapter{1, {holos::Block{1, {holos::Segment{"small", engine}}}}, {}});
                chapters.push_back(holos::Chapter{2, {holos::Block{1, {holos::Segment{"big", engine}}}}, {}});
                std::string job_id;
                {
                    std::lock_guard lock(jobs.mutex);
                    const std::string key = catch_exc ? "s188-io-catching" : "s188-io-direct";
                    job_id = jobs.create(std::move(chapters), true, 1.0, false,
                                         key, "fp-" + key, "r1", "", engine->rate(), false, false);
                    if (job_id.empty()) _exit(3);
                }
                wait_for_state(jobs, job_id, "failed");
                std::lock_guard lock(jobs.mutex);
                auto job = jobs.lookup(job_id);
                if (!job) _exit(4);
                if (job->failure != "artifact_write_failed") {
                    std::cerr << "s188 io expected artifact_write_failed, got " << job->failure << '\n';
                    _exit(5);
                }
                if (job->completed_chapters != 1) {
                    std::cerr << "s188 io expected completed_chapters=1, got " << job->completed_chapters << '\n';
                    _exit(6);
                }
                if (!std::filesystem::exists(job->dir / "1" / "chapter.wav.ready")) _exit(7);
                if (std::filesystem::exists(job->dir / "2" / "chapter.wav.ready")) _exit(8);
                _exit(0);
            } catch (const std::exception& e) {
                std::cerr << "s188 io child exception: " << e.what() << '\n';
                _exit(9);
            }
        }
        int status = 0;
        require(::waitpid(pid, &status, 0) == pid, "s188 waitpid");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                std::string("s188 genuine write error child failed (catch_exc=") +
                (catch_exc ? "true" : "false") + "), exit=" + std::to_string(WEXITSTATUS(status)));
    }
}

int main() {
    run_s79_named_owner_timing_generation();
    run_s80_chapter_limit_maps_to_output_limit();
    run_s188_pcm_limit_classification();

    try {
        run_fake_clock_expiry();
        run_fake_clock_expiry_while_worker_busy();
        run_s137_retry_grace_bounds_and_explicit_release();
        std::cout << "Jobs fake-clock expiry contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
