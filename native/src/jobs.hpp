#pragma once
#include "chapter.hpp"
#include "holos/gateway.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdlib>
#include <openssl/evp.h>

namespace holos {
struct Segment {
    std::string text;
    std::shared_ptr<Engine> engine;
};
struct Block { int id; std::vector<Segment> segments; };
inline constexpr std::array<std::string_view,3> artifact_names{
    "chapter.wav", "chapter.wav.idx", "chapter.wav.ready"
};

inline std::string hex_digest(std::span<const unsigned char> bytes) {
    constexpr std::string_view hex="0123456789abcdef";
    std::string result;
    result.reserve(2*bytes.size());
    for (auto x:bytes) { result.push_back(hex[x >> 4]); result.push_back(hex[x & 15]); }
    return result;
}

struct Artifact {
    uint64_t bytes = 0;
    std::string sha256;
};

inline Artifact measure_artifact(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    if (!file || !hash || EVP_DigestInit_ex(hash.get(),EVP_sha256(),nullptr)!=1)
        throw std::runtime_error("artifact_hash");
    std::array<char,64*1024> buffer;
    Artifact artifact;
    while (file.read(buffer.data(),buffer.size()) || file.gcount()) {
        auto count=static_cast<size_t>(file.gcount());
        if (EVP_DigestUpdate(hash.get(),buffer.data(),count)!=1) throw std::runtime_error("artifact_hash");
        artifact.bytes+=count;
    }
    std::array<unsigned char,EVP_MAX_MD_SIZE> digest;
    unsigned size=0;
    if (file.bad() || !file.eof() || EVP_DigestFinal_ex(hash.get(),digest.data(),&size)!=1 || size!=32)
        throw std::runtime_error("artifact_hash");
    artifact.sha256=hex_digest(std::span(digest).first(size));
    return artifact;
}

struct Chapter {
    int id;
    std::vector<Block> blocks;
    std::array<Artifact,artifact_names.size()> artifacts{};
};
class Jobs {
    using Clock = std::chrono::steady_clock;
public:
    struct Job {
        std::filesystem::path dir;
        std::vector<Chapter> chapters;
        size_t completed_chapters = 0;
        uint64_t pcm_bytes = 0;
        bool book = false;
        bool prepared = false;
        bool flashsr = false;
        int rate = 0;
        double speed = 1.0;
        std::atomic_bool cancel{false};
        std::string fingerprint;
        std::string recipe;
        std::string voice_plan;
        std::string state = "queued";
        std::string_view failure;
        size_t done = 0, total = 0;
        Clock::time_point ended{};
        ~Job() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    };
    using Handle = std::shared_ptr<Job>;
    std::mutex mutex;
private:
    std::shared_ptr<Engine> engine_;
    std::filesystem::path root_;
    std::map<std::string, Handle> jobs_;
    std::deque<Handle> queue_;
    std::condition_variable cv_;
    bool stopping_ = false;
    uint64_t sequence_ = 0;
    std::thread worker_;
    void run() {
        std::unique_lock lock(mutex);
        while (!stopping_) {
            std::erase_if(jobs_, [](const auto& item) {
                auto ended = item.second->ended;
                return ended != Clock::time_point{} && Clock::now()-ended >= std::chrono::minutes(15);
            });
            if (queue_.empty()) { cv_.wait_for(lock, std::chrono::minutes(1)); continue; }
            auto job = queue_.front();
            queue_.pop_front();
            job->state = "rendering";
            lock.unlock();
            bool ok = false;
            std::string_view failure = "stage_unavailable";
            std::array<Artifact,artifact_names.size()> artifacts;
            try {
                auto& chapter = job->chapters.at(job->completed_chapters);
                auto path = job->dir / std::to_string(chapter.id);
                ChapterWriter writer(path,job->rate);
                size_t rendered = 0;
                constexpr uint64_t book_limit = 1024ULL * 1024 * 1024;
                for (const auto& block : chapter.blocks) {
                    if (job->cancel) break;
                    writer.begin(block.id);
                    const auto block_start = job->pcm_bytes;
                    failure = "synthesis_failed";
                    PcmSink sink([&]{ return job->cancel.load(); }, [&](auto pcm){
                        if (pcm.size_bytes() > book_limit-job->pcm_bytes) {
                            failure = "output_limit";
                            throw std::runtime_error("book_limit");
                        }
                        failure = "artifact_write_failed";
                        writer.append(pcm);
                        failure = "synthesis_failed";
                        job->pcm_bytes += pcm.size_bytes();
                        return true;
                    });
                    bool complete = true;
                    for (const auto& segment : block.segments) {
                        if (job->cancel) { complete = false; break; }
                        if (!segment.engine || segment.engine->rate()!=job->rate)
                            throw std::logic_error("incompatible segment engine");
                        const auto before=job->pcm_bytes;
                        const auto speed=static_cast<float>(job->speed);
                        const auto result = job->prepared ? segment.engine->synthesize_prepared(segment.text,speed,sink)
                                                          : segment.engine->synthesize(segment.text,speed,sink);
                        if (result != EngineResult::completed) {
                            complete = false;
                            break;
                        }
                        if ((!job->voice_plan.empty() || job->flashsr) && job->pcm_bytes==before) {
                            failure = "no_speech";
                            complete = false;
                            break;
                        }
                    }
                    if (!complete || job->cancel) break;
                    if (job->pcm_bytes == block_start) {
                        failure = "no_speech";
                        break;
                    }
                    failure = "artifact_write_failed";
                    unsigned pause_bytes=job->rate*260/1000*2;
                    if (pause_bytes > book_limit-job->pcm_bytes) {
                        failure = "output_limit";
                        throw std::runtime_error("book_limit");
                    }
                    writer.finish_block();
                    job->pcm_bytes += pause_bytes;
                    ++rendered;
                    std::lock_guard guard(mutex);
                    ++job->done;
                }
                if (rendered == chapter.blocks.size() && !job->cancel) {
                    failure = "artifact_publish_failed";
                    writer.publish();
                    for (size_t i=0;i<artifact_names.size();++i)
                        artifacts[i]=measure_artifact(path / artifact_names[i]);
                    ok=true;
                }
            } catch (...) {}
            lock.lock();
            auto& chapter=job->chapters[job->completed_chapters];
            if (ok && !job->cancel) {
                chapter.artifacts=std::move(artifacts);
                chapter.blocks.clear();
                ++job->completed_chapters;
                if (job->completed_chapters < job->chapters.size()) {
                    job->state="queued";
                    queue_.push_back(job);
                    continue;
                }
                job->state="ready";
            } else {
                job->state=job->cancel ? "cancelled" : "failed";
                if (!job->cancel) job->failure=failure;
                std::error_code ec;
                std::filesystem::remove_all(job->dir / std::to_string(chapter.id),ec);
                for (auto& pending:job->chapters) pending.blocks.clear();
            }
            job->ended = Clock::now();
        }
    }
public:
    explicit Jobs(std::shared_ptr<Engine> engine) : engine_(std::move(engine)) {
        auto pattern = (std::filesystem::temp_directory_path() / "holos-chapters-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::runtime_error("offline_storage");
        root_ = pattern;
        worker_ = std::thread([this]{run();});
    }
    ~Jobs() {
        { std::lock_guard guard(mutex); stopping_ = true; for (auto& item : jobs_) item.second->cancel = true; }
        cv_.notify_one();
        worker_.join();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    const Engine& engine() const noexcept { return *engine_; }
    const std::shared_ptr<Engine>& engine_handle() const noexcept { return engine_; }
    // Caller holds mutex for all operations below.
    std::string create(std::vector<Chapter> chapters, bool book, double speed, bool prepared, std::string id, std::string fingerprint,
                       std::string recipe, std::string voice_plan, int rate, bool flashsr) {
        if (jobs_.size() >= 4) return {};
        auto generation = std::to_string(++sequence_);
        if (id.empty()) id = root_.filename().string() + "-" + generation;
        auto job = std::make_shared<Job>();
        job->dir = root_ / generation;
        job->fingerprint = std::move(fingerprint);
        job->recipe = std::move(recipe);
        job->voice_plan = std::move(voice_plan);
        std::filesystem::create_directory(job->dir);
        job->book=book;
        job->speed=speed;
        job->prepared=prepared;
        job->rate=rate;
        job->flashsr=flashsr;
        for (const auto& chapter:chapters) job->total+=chapter.blocks.size();
        job->chapters=std::move(chapters);
        jobs_.emplace(id,job);
        queue_.push_back(job);
        cv_.notify_one();
        return id;
    }
    Handle lookup(const std::string& id) {
        auto it = jobs_.find(id);
        return it == jobs_.end() ? nullptr : it->second;
    }
    void erase(const std::string& id, const Handle& job) {
        job->cancel = true;
        if (job->state == "rendering") return;
        std::erase(queue_,job);
        jobs_.erase(id);
    }
};
}
