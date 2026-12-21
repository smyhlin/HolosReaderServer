#pragma once
#include "chapter.hpp"
#include "holos/gateway.hpp"
#include "holos/owner_store.hpp"
#include "timing_diagnostics.hpp"
#include <sys/stat.h>
#ifdef HOLOS_EXPERIMENTAL_EMOTION
#include "emotion_http.hpp"
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdlib>
#include <unistd.h>
#include <openssl/evp.h>

namespace holos {
struct Segment {
    std::string text;
    std::shared_ptr<Engine> engine;
    NarrationControl control{};
    std::size_t start_utf16 = 0;
};
struct Block { int id; std::vector<Segment> segments; };
inline constexpr std::array<std::string_view,3> artifact_names{
    "chapter.wav", "chapter.wav.idx", "chapter.wav.ready"
};
inline constexpr std::array<std::string_view,3> opus_artifact_names{
    "chapter.ogg", "chapter.wav.idx", "chapter.wav.ready"
};
inline constexpr const std::array<std::string_view,3>& artifact_names_for(bool ogg_opus) noexcept {
    return ogg_opus ? opus_artifact_names : artifact_names;
}

inline std::string sha256_hex_string(std::string_view input) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(hash.get(), input.data(), input.size()) != 1)
        throw std::runtime_error("artifact_hash");
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned size = 0;
    if (EVP_DigestFinal_ex(hash.get(), digest.data(), &size) != 1 || size != 32)
        throw std::runtime_error("artifact_hash");
    return hex_digest(std::span(digest).first(size));
}

struct Chapter {
    int id;
    std::vector<Block> blocks;
    std::array<Artifact,artifact_names.size()> artifacts{};
    std::optional<Artifact> timing_artifact;
};
struct JobSpoolError : std::runtime_error { using std::runtime_error::runtime_error; };

class Jobs {
public:
    using Clock = std::chrono::steady_clock;
    using ClockFn = std::function<Clock::time_point()>;
    static constexpr auto retention = std::chrono::minutes(15);
    static constexpr auto retry_grace = std::chrono::minutes(5);
    static constexpr auto max_retry_retention = std::chrono::minutes(45);
    struct Job {
        std::filesystem::path dir;
        std::vector<Chapter> chapters;
        size_t completed_chapters = 0;
        uint64_t pcm_bytes = 0;
        bool book = false;
        bool prepared = false;
        bool flashsr = false;
        bool ogg_opus = false;
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        std::shared_ptr<research::PacingJob> pacing;
        std::shared_ptr<research::ParagraphPacing> paragraph_pacing;
#endif
        int rate = 0;
        double speed = 1.0;
        std::atomic_bool cancel{false};
        std::string owner_id = std::string(default_single_owner_id);
        std::string id;
        std::string fingerprint;
        std::string recipe;
        std::string voice_plan;
        std::string narration_controls_recipe;
        std::string narration_controls_plan;
        std::string state = "queued";
        std::string_view failure;
        size_t done = 0, total = 0;
        Clock::time_point created_at{};
        Clock::time_point enqueued_at{};
        std::optional<Clock::time_point> first_pcm_at{};
        Clock::duration queue_wait{};
        Clock::duration synthesis_time{};
        uint64_t timing_pcm_frames = 0;
        bool timing_recorded = false;
        std::shared_ptr<const void> generation_pin;
        ClockFn clock;
        std::mutex lease_mutex;
        std::atomic<size_t> active_downloads{0};
        size_t active_lease_count = 0;
        Clock::time_point last_download_ended{};
        Clock::time_point ended{};
        ~Job() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    };
    using Handle = std::shared_ptr<Job>;
    class DownloadLease {
    public:
        DownloadLease() = default;
        explicit DownloadLease(Handle job) noexcept : job_(std::move(job)) {
            if (job_) {
                std::lock_guard lock(job_->lease_mutex);
                ++job_->active_lease_count;
                job_->active_downloads.store(job_->active_lease_count, std::memory_order_release);
            }
        }
        DownloadLease(const DownloadLease&) = delete;
        DownloadLease& operator=(const DownloadLease&) = delete;
        DownloadLease(DownloadLease&& other) noexcept : job_(std::move(other.job_)) {}
        DownloadLease& operator=(DownloadLease&& other) noexcept {
            if (this != &other) {
                release();
                job_ = std::move(other.job_);
            }
            return *this;
        }
        ~DownloadLease() { release(); }
        explicit operator bool() const noexcept { return static_cast<bool>(job_); }
        const Handle& job() const noexcept { return job_; }
        void release() noexcept {
            if (job_) {
                {
                    std::lock_guard lock(job_->lease_mutex);
                    if (job_->active_lease_count > 0) --job_->active_lease_count;
                    job_->active_downloads.store(job_->active_lease_count, std::memory_order_release);
                    if (job_->active_lease_count == 0 && job_->clock) {
                        try {
                            job_->last_download_ended = job_->clock();
                        } catch (...) {}
                    }
                }
                job_.reset();
            }
        }
    private:
        Handle job_;
    };
    std::mutex mutex;
private:
    std::shared_ptr<TimingDiagnostics> timings_;
    ClockFn now_;
    std::filesystem::path root_;
    std::size_t max_total_jobs_ = 4;
    using JobKey = std::pair<std::string, std::string>;
    std::map<JobKey, Handle> jobs_;
    std::deque<Handle> queue_;
    std::condition_variable cv_;
    bool stopping_ = false;
    uint64_t sequence_ = 0;
    std::thread worker_;
    static bool is_job_expired(Job& job, Clock::time_point now) {
        if (job.ended == Clock::time_point{}) return false;
        std::lock_guard lock(job.lease_mutex);
        const auto hard_deadline = job.ended + max_retry_retention;
        if (now >= hard_deadline) return true;
        if (job.active_lease_count > 0) return false;
        auto effective_deadline = job.ended + retention;
        if (job.last_download_ended != Clock::time_point{}) {
            const auto grace_deadline = std::min(job.last_download_ended + retry_grace, hard_deadline);
            effective_deadline = std::max(effective_deadline, grace_deadline);
        }
        return now >= effective_deadline;
    }
    void purge_expired_locked(Clock::time_point now) {
        std::erase_if(jobs_, [now](const auto& item) {
            return is_job_expired(*item.second, now);
        });
    }
    void record_job_timing(Job& job, TimingOutcome outcome, Clock::time_point ended,
                           TimingSynthesisStatus synth_status) {
        if (!timings_ || job.timing_recorded) return;
        job.timing_recorded = true;
        std::optional<SaveStorageStage> storage_failure;
        if (job.failure == "stage_unavailable") storage_failure = SaveStorageStage::staging;
        else if (job.failure == "artifact_write_failed" || job.failure == "output_limit")
            storage_failure = SaveStorageStage::writing;
        else if (job.failure == "artifact_publish_failed") storage_failure = SaveStorageStage::publication;
        else if (job.failure == "emotion_receipt_failed") storage_failure = SaveStorageStage::receipt;
        else if (job.failure == "no_speech") synth_status = TimingSynthesisStatus::no_speech;

        // A sink exception interrupts an active engine call; it is not an inference error.
        if (storage_failure && synth_status == TimingSynthesisStatus::failed)
            synth_status = TimingSynthesisStatus::cancelled;
        const auto delivery_status = storage_failure ? TimingDeliveryStatus::failed
            : outcome == TimingOutcome::completed ? TimingDeliveryStatus::succeeded
                                                 : TimingDeliveryStatus::not_started;
        std::optional<double> first_pcm_ms;
        if (job.first_pcm_at) first_pcm_ms = duration_ms(*job.first_pcm_at - job.created_at);
        TimingAddonStages addons{
            .prepared_text = job.prepared,
            .adaptive_voice = !job.voice_plan.empty(),
            .flashsr = job.flashsr,
            .ogg_opus = job.ogg_opus,
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            .emotion_pacing = static_cast<bool>(job.pacing || job.paragraph_pacing),
#endif
        };
        timings_->record(TimingEvent{
            .operation = TimingOperation::save,
            .queued = true,
            .outcome = outcome,
            .synthesis_status = synth_status,
            .delivery_status = delivery_status,
            .queue_wait_ms = duration_ms(job.queue_wait),
            .server_first_pcm_ms = first_pcm_ms,
            .synthesis_ms = duration_ms(job.synthesis_time),
            .total_ms = duration_ms(ended - job.created_at),
            .pcm_frames = job.timing_pcm_frames,
            .sample_rate = job.rate,
            .addons = addons,
            .storage_failure = storage_failure,
        });
    }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
    static void finish_pacing(Job& job) {
        using namespace research;
        auto& p=*job.pacing;
        enforce(p.decisions.size()==p.blocks.size(),"emotion_partial_plan");
        Json terminal{{"emotionBlockDecisions",Json::array()},{"emotionChapterReceipts",Json::array()}};
        std::vector<Digest> decisions,artifacts;
        for(std::size_t i=0;i<p.blocks.size();++i) {
            decisions.push_back(p.decisions[i].output);
            terminal["emotionBlockDecisions"].push_back(decision_fields(p.blocks[i],p.decisions[i]));
        }
        for(const auto& chapter:job.chapters) {
            Json records=Json::array();
            std::array<ArtifactTranscript,artifact_names.size()> entries;
            for(std::size_t i=0;i<entries.size();++i) {
                const auto& a=chapter.artifacts[i];
                entries[i]={artifact_names[i],a.bytes,from_hex(a.sha256)};
                records.push_back({{"name",artifact_names[i]},{"bytes",a.bytes},{"sha256",a.sha256}});
            }
            auto digest=chapter_receipt(chapter.id,entries);
            terminal["emotionChapterReceipts"].push_back({{"chapter",chapter.id},{"sampleRate",emotion_rate},
                                                          {"artifacts",std::move(records)},{"receiptSha256",digest.hex()}});
            artifacts.push_back(digest);
        }
        const auto plan=ordered_plan("holos-emotion-plan-decisions-v1\n",p.blocks,decisions);
        terminal["pacingPlanSha256"]=plan.hex();
        terminal["finalReceiptSha256"]=final_receipt(p.request_sha,p.input_plan,plan,artifacts).hex();
        // Leave a conservative margin for the unchanged status wrapper; never serve a partial report.
        enforce(terminal.dump().size()<=emotion_ready_max-8192,"emotion_receipt_byte_cap");
        p.terminal=std::move(terminal);
        p.blocks.clear();p.decisions.clear();
    }
#endif
    void run() {
        std::unique_lock lock(mutex);
        while (!stopping_) {
            purge_expired_locked(now_());
            if (queue_.empty()) { cv_.wait_for(lock, std::chrono::minutes(1)); continue; }
            auto job = queue_.front();
            queue_.pop_front();
            const auto chapter_started = timings_ ? now_() : Clock::time_point{};
            if (timings_) job->queue_wait += (chapter_started - job->enqueued_at);
            job->state = "rendering";
            lock.unlock();
            bool ok = false;
            std::string_view failure = "stage_unavailable";
            auto synth_status = TimingSynthesisStatus::not_started;
            std::array<Artifact,artifact_names.size()> artifacts;
            std::optional<Artifact> timing_artifact;
            try {
                auto& chapter = job->chapters.at(job->completed_chapters);
                auto path = job->dir / std::to_string(chapter.id);
                ChapterWriter writer(path,job->rate,job->ogg_opus);
                // Reader API v1 contract (#79): sha256(recipe:requestSha256:jobId)[0..39] for all owners.
                // Owner isolation is enforced by owner-partitioned job lookup, storage, and artifact access.
                const auto gen_seed = job->recipe + ":" + job->fingerprint + ":" + job->id;
                const auto generation = sha256_hex_string(gen_seed).substr(0, 40);
                writer.configure_timing(generation, job->prepared ? "utf16_prepared" : "utf16_original");
                size_t rendered = 0;
                constexpr uint64_t book_limit = 1024ULL * 1024 * 1024;
                for (const auto& block : chapter.blocks) {
                    if (job->cancel) break;
                    writer.begin(block.id);
                    const auto block_start = job->pcm_bytes;
                    std::vector<TimedSpan> block_spans;
                    std::vector<TimingSpan> seg_spans;
                    bool accept_segment_spans = false;
                    const auto utf16_units = [](std::string_view s) {
                        std::size_t units = 0;
                        for (std::size_t i = 0; i < s.size();) {
                            const unsigned char b = static_cast<unsigned char>(s[i]);
                            if (b < 0x80) { ++i; ++units; }
                            else if ((b & 0xe0) == 0xc0) { i += 2; ++units; }
                            else if ((b & 0xf0) == 0xe0) { i += 3; ++units; }
                            else if ((b & 0xf8) == 0xf0) { i += 4; units += 2; }
                            else { ++i; ++units; }
                        }
                        return units;
                    };
                    failure = "synthesis_failed";
                    PcmSink sink([&]{ return job->cancel.load(); }, [&](auto pcm){
                        if (timings_ && !pcm.empty()) {
                            if (!job->first_pcm_at) job->first_pcm_at = now_();
                            job->timing_pcm_frames += pcm.size();
                        }
                        if (pcm.size_bytes() > book_limit-job->pcm_bytes) {
                            failure = "output_limit";
                            throw std::runtime_error("book_limit");
                        }
                        const auto prior_stage = failure;
                        failure = "artifact_write_failed";
                        try {
                            writer.append(pcm);
                        } catch (const ChapterLimitError&) {
                            failure = "output_limit";
                            throw;
                        }
                        failure = prior_stage;
                        job->pcm_bytes += pcm.size_bytes();
                        return true;
                    }, [&](TimingSpan sp) {
                        if (accept_segment_spans) seg_spans.push_back(sp);
                    });
                    bool complete = true;
                    auto speed=static_cast<float>(job->speed);
                    unsigned pause_ms=260;
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                    if (job->paragraph_pacing) {
                        failure="emotion_pacing_failed";
                        std::vector<std::string_view> prepared;
                        prepared.reserve(block.segments.size());
                        for (const auto& segment:block.segments) prepared.push_back(segment.text);
                        const auto tempo=job->paragraph_pacing->estimate(prepared,job->speed,research::Access::save,
                                                                        [&]{return sink.cancelled();});
                        speed=tempo.speed_milli/1000.f;
                        pause_ms=tempo.pause_ms;
                        failure="synthesis_failed";
                    }
#endif
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                    if(job->pacing) {
                        failure="emotion_pacing_failed";
                        synth_status = TimingSynthesisStatus::failed;
                        job->pacing->render(chapter.id,block.id,[&]{return sink.cancelled();},
                                            [&](auto pcm){return sink.send(pcm);});
                        synth_status = TimingSynthesisStatus::succeeded;
                    } else
#endif
                    {
                        std::string prev_voice_key;
                        unsigned prev_break_ms = 0;
                        constexpr unsigned kVoiceTransitionPauseMs = 135;
                        for (std::size_t si = 0; si < block.segments.size(); ++si) {
                            const auto& segment = block.segments[si];
                            if (job->cancel) { complete = false; break; }
                            if (!segment.engine || segment.engine->rate()!=job->rate)
                                throw std::logic_error("incompatible segment engine");
                            std::string cur_voice_key(segment.engine->voice());
                            cur_voice_key.push_back('|');
                            cur_voice_key.append(segment.engine->recipe());
                            if (si != 0 && cur_voice_key != prev_voice_key && prev_break_ms < kVoiceTransitionPauseMs) {
                                const unsigned transition_ms = kVoiceTransitionPauseMs - prev_break_ms;
                                if (!emit_narration_break(transition_ms, job->rate,
                                                          [&](auto pcm) { return sink.send(pcm); },
                                                          [&] { return sink.cancelled(); })) {
                                    complete = false;
                                    break;
                                }
                            }
                            const std::uint64_t seg_start_frame = (job->pcm_bytes - block_start) / 2;
                            seg_spans.clear();
                            accept_segment_spans = (segment.engine->offline_timing_granularity() == "sentence");
                            const auto before=job->pcm_bytes;
                            const float seg_speed = segment.control.has_rate
                                ? effective_narration_speed(job->speed, segment.control)
                                : speed;
                            synth_status = TimingSynthesisStatus::failed;
                            const auto result = job->prepared ? segment.engine->synthesize_prepared(segment.text,seg_speed,sink)
                                                              : segment.engine->synthesize(segment.text,seg_speed,sink);
                            accept_segment_spans = false;
                            if (result != EngineResult::completed) {
                                complete = false;
                                break;
                            }
                            // Only this segment's PCM counts, never a previous segment or a break.
                            if (job->pcm_bytes == before) {
                                failure = "no_speech";
                                complete = false;
                                break;
                            }
                            const std::uint64_t seg_end_frame = (job->pcm_bytes - block_start) / 2;
                            const std::size_t seg_utf16_end = segment.start_utf16 + utf16_units(segment.text);
                            for (const auto& sp : seg_spans) {
                                if (sp.utf16_end <= sp.utf16_start) continue;
                                const std::size_t u0 = segment.start_utf16 + sp.utf16_start;
                                const std::size_t u1 = std::min(segment.start_utf16 + sp.utf16_end, seg_utf16_end);
                                if (u1 <= u0) continue;
                                const std::uint64_t f0 = seg_start_frame + sp.start_frame;
                                const std::uint64_t f1 = std::min(seg_start_frame + sp.end_frame, seg_end_frame);
                                if (f1 <= f0 || f0 >= seg_end_frame) continue;
                                if (!block_spans.empty()) {
                                    const auto& prev = block_spans.back();
                                    if (f0 < prev.end_frame || u0 < prev.utf16_end) continue;
                                }
                                block_spans.push_back(TimedSpan{u0, u1, f0, f1});
                            }
                            synth_status = TimingSynthesisStatus::succeeded;
                            prev_voice_key = std::move(cur_voice_key);
                            prev_break_ms = 0;
                            if (segment.control.has_break_ms && segment.control.break_ms > 0) {
                                prev_break_ms = segment.control.break_ms;
                                if (!emit_narration_break(segment.control.break_ms, job->rate,
                                                          [&](auto pcm) { return sink.send(pcm); },
                                                          [&] { return sink.cancelled(); })) {
                                    complete = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (!complete || job->cancel) break;
                    if (job->pcm_bytes == block_start) {
                        failure = "no_speech";
                        break;
                    }
                    const std::uint64_t speech_frames = (job->pcm_bytes - block_start) / 2;
                    for (auto& sp : block_spans) {
                        if (sp.end_frame > speech_frames) sp.end_frame = speech_frames;
                    }
                    const bool is_paced =
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                        static_cast<bool>(job->pacing);
#else
                        false;
#endif
                    const auto block_granularity = (!is_paced && !block_spans.empty())
                        ? TimingGranularity::sentence
                        : TimingGranularity::block;
                    failure = "artifact_write_failed";
                    unsigned pause_bytes=job->rate*pause_ms/1000*2;
                    if (pause_bytes > book_limit-job->pcm_bytes) {
                        failure = "output_limit";
                        throw std::runtime_error("book_limit");
                    }
                    writer.finish_block(pause_ms, block_granularity,
                                        block_granularity == TimingGranularity::sentence ? std::move(block_spans) : std::vector<TimedSpan>{});
                    job->pcm_bytes += pause_bytes;
                    ++rendered;
                    std::lock_guard guard(mutex);
                    ++job->done;
                }
                if (rendered == chapter.blocks.size() && !job->cancel) {
                    failure = "artifact_publish_failed";
                    timing_artifact = writer.publish();
                    const auto& names = artifact_names_for(job->ogg_opus);
                    for (size_t i=0;i<names.size();++i)
                        artifacts[i]=measure_artifact(path / names[i]);
                    ok=true;
                }
            } catch (const ChapterLimitError&) {
                failure = "output_limit";
            } catch (...) {}
            const auto chapter_ended = timings_ ? now_() : Clock::time_point{};
            lock.lock();
            if (timings_) job->synthesis_time += (chapter_ended - chapter_started);
            auto& chapter=job->chapters[job->completed_chapters];
            if (ok && !job->cancel) {
                chapter.artifacts=std::move(artifacts);
                chapter.timing_artifact=std::move(timing_artifact);
                chapter.blocks.clear();
                ++job->completed_chapters;
                if (job->completed_chapters < job->chapters.size()) {
                    job->state="queued";
                    if (timings_) job->enqueued_at = chapter_ended;
                    queue_.push_back(job);
                    continue;
                }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                if (job->pacing) {
                    try {
                        finish_pacing(*job);
                        job->state = "ready";
                    } catch (...) {
                        job->pacing->blocks.clear();
                        job->pacing->decisions.clear();
                        job->state = "failed";
                        job->failure = "emotion_receipt_failed";
                        job->completed_chapters = 0;
                        std::error_code ec;
                        std::filesystem::remove_all(job->dir, ec);
                    }
                } else
#endif
                job->state = "ready";
            } else {
                job->state=job->cancel ? "cancelled" : "failed";
                if (!job->cancel) job->failure=failure;
                std::error_code ec;
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                if(job->pacing) {
                    job->pacing->blocks.clear();job->pacing->decisions.clear();
                    job->completed_chapters=0;
                    std::filesystem::remove_all(job->dir,ec);
                } else
#endif
                std::filesystem::remove_all(job->dir / std::to_string(chapter.id),ec);
                for (auto& pending:job->chapters) pending.blocks.clear();
            }
            // Terminal receipts and downloads need artifacts, not model sessions.
            job->generation_pin.reset();
            job->ended = now_();
            const auto outcome = job->state == "ready"
                ? TimingOutcome::completed
                : (job->state == "cancelled" ? TimingOutcome::cancelled : TimingOutcome::failed);
            if (outcome == TimingOutcome::cancelled) synth_status = TimingSynthesisStatus::cancelled;
            record_job_timing(*job, outcome, job->ended, synth_status);
        }
    }
public:
    explicit Jobs(std::shared_ptr<TimingDiagnostics> timings = {},
                  ClockFn clock_fn = {}, std::size_t max_total_jobs = 4)
        : timings_(std::move(timings)),
          now_(clock_fn ? std::move(clock_fn) : ClockFn([] { return Clock::now(); })),
          max_total_jobs_(std::max<std::size_t>(4, max_total_jobs)) {
        auto pattern = (std::filesystem::temp_directory_path() / "holos-chapters-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::runtime_error("offline_storage");
        root_ = pattern;
        ::chmod(root_.c_str(), 0700);
        worker_ = std::thread([this]{run();});
    }
    ~Jobs() {
        { std::lock_guard guard(mutex); stopping_ = true; for (auto& item : jobs_) item.second->cancel = true; }
        cv_.notify_one();
        worker_.join();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    // Caller holds mutex for all operations below.
    size_t active_job_count_for_owner(std::string_view owner_id) {
        purge_expired_locked(now_());
        size_t count = 0;
        for (const auto& [key, _] : jobs_) {
            if (key.first == owner_id) ++count;
        }
        return count;
    }
    std::string create(std::vector<Chapter> chapters, bool book, double speed, bool prepared, std::string id, std::string fingerprint,
                       std::string recipe, std::string voice_plan, int rate, bool flashsr, bool ogg_opus = false
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                       ,std::shared_ptr<research::PacingJob> pacing={},
                       std::shared_ptr<research::ParagraphPacing> paragraph_pacing={}
#endif
                       ,std::string narration_controls_recipe = {}, std::string narration_controls_plan = {}
                       ,std::shared_ptr<const void> generation_pin = {}
                       ,std::string owner_id = std::string(default_single_owner_id)
                       ,std::size_t max_owner_jobs = default_owner_max_active_jobs
                       ) {
        const auto now = now_();
        purge_expired_locked(now);
        if (jobs_.size() >= max_total_jobs_) return {};
        if (active_job_count_for_owner(owner_id) >= max_owner_jobs) return {};
        auto generation = std::to_string(++sequence_);
        if (id.empty()) id = root_.filename().string() + "-" + generation;
        auto job = std::make_shared<Job>();
        job->clock = now_;
        job->dir = root_ / generation;
        job->owner_id = owner_id;
        job->id = id;
        job->fingerprint = std::move(fingerprint);
        job->recipe = std::move(recipe);
        job->voice_plan = std::move(voice_plan);
        job->narration_controls_recipe = std::move(narration_controls_recipe);
        job->narration_controls_plan = std::move(narration_controls_plan);
        std::error_code dir_ec;
        if (!std::filesystem::create_directory(job->dir, dir_ec) || dir_ec) {
            throw JobSpoolError("job_spool_unavailable");
        }
        ::chmod(job->dir.c_str(), 0700);
        job->book=book;
        job->speed=speed;
        job->prepared=prepared;
        job->rate=rate;
        job->flashsr=flashsr;
        job->ogg_opus=ogg_opus;
        job->generation_pin=std::move(generation_pin);
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        job->pacing=std::move(pacing);
        job->paragraph_pacing=std::move(paragraph_pacing);
#endif
        for (const auto& chapter:chapters) job->total+=chapter.blocks.size();
        job->chapters=std::move(chapters);
        if (timings_) {
            job->created_at = now;
            job->enqueued_at = now;
        }
        jobs_.emplace(JobKey{std::move(owner_id), id}, job);
        queue_.push_back(job);
        cv_.notify_one();
        return id;
    }
    Handle lookup(std::string_view owner_id, const std::string& id) {
        purge_expired_locked(now_());
        auto it = jobs_.find(JobKey{std::string(owner_id), id});
        return it == jobs_.end() ? nullptr : it->second;
    }
    Handle lookup(const std::string& id) {
        return lookup(default_single_owner_id, id);
    }
    DownloadLease admit_download(const Handle& job) const noexcept {
        return DownloadLease(job);
    }
    size_t active_job_count() {
        purge_expired_locked(now_());
        return jobs_.size();
    }
    void purge_expired() {
        std::lock_guard lock(mutex);
        purge_expired_locked(now_());
    }
    size_t queue_depth() const noexcept { return queue_.size(); }
    void fill_runtime_state(TimingRuntimeState& state) {
        purge_expired_locked(now_());
        state.save_queue_depth = queue_.size();
        state.active_save_jobs = jobs_.size();
        state.max_save_jobs = max_total_jobs_;
        state.rendering_save_jobs = 0;
        state.spooled_bytes = 0;
        for (const auto& [_, job] : jobs_) {
            if (job->state == "rendering") ++state.rendering_save_jobs;
            for (size_t i = 0; i < job->completed_chapters; ++i) {
                const auto& chapter = job->chapters[i];
                for (const auto& artifact : chapter.artifacts) state.spooled_bytes += artifact.bytes;
                if (chapter.timing_artifact) state.spooled_bytes += chapter.timing_artifact->bytes;
            }
        }
        state.spool_enabled = true;
        state.spool_writable = (::access(root_.c_str(), W_OK | X_OK) == 0);
        std::error_code ec;
        const auto space = std::filesystem::space(root_, ec);
        if (!ec) {
            state.spool_free_bytes = space.available;
            state.spool_capacity_bytes = space.capacity;
        }
    }
    void erase(std::string_view owner_id, const std::string& id, const Handle& job) {
        if (!job || job->owner_id != owner_id) return;
        job->cancel = true;
        if (job->state == "rendering") return;
        if (timings_ && job->state == "queued") {
            const auto now = now_();
            job->queue_wait += (now - job->enqueued_at);
            record_job_timing(*job, TimingOutcome::cancelled, now, TimingSynthesisStatus::cancelled);
        }
        std::erase(queue_, job);
        jobs_.erase(JobKey{std::string(owner_id), id});
    }
    void erase(const std::string& id, const Handle& job) {
        erase(default_single_owner_id, id, job);
    }
};
}
