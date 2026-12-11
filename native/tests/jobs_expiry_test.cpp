#include "jobs.hpp"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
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
    holos::Jobs jobs(engine, {}, fake_clock);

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
    holos::Jobs jobs(engine, {}, fake_clock);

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
    holos::Jobs jobs(engine, {}, fake_clock);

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
    holos::Jobs jobs(engine);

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
    holos::Jobs jobs(engine);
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

int main() {
    run_s79_named_owner_timing_generation();
    run_s80_chapter_limit_maps_to_output_limit();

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
