#pragma once

#include "holos/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

class Engine;

struct MemorySnapshot {
    std::uint64_t rss_bytes = 0;
    std::uint64_t peak_rss_bytes = 0;
};

inline MemorySnapshot read_process_memory() {
    MemorySnapshot snap;
    std::ifstream status("/proc/self/status");
    std::string line;
    auto parse_kib = [](std::string_view text) -> std::uint64_t {
        std::size_t i = 0;
        while (i < text.size() && (text[i] < '0' || text[i] > '9')) ++i;
        std::uint64_t val = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            val = val * 10 + static_cast<std::uint64_t>(text[i] - '0');
            ++i;
        }
        return val * 1024ULL;
    };
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) snap.rss_bytes = parse_kib(line);
        else if (line.rfind("VmHWM:", 0) == 0) snap.peak_rss_bytes = parse_kib(line);
    }
    return snap;
}

struct ProfileGeneration {
    std::uint64_t generation = 0;
    std::string profile_id;
    std::shared_ptr<Engine> live;
    std::shared_ptr<Engine> offline;
    bool warmed = false;
    double init_ms = 0.0;
    double warmup_ms = 0.0;
    std::uint64_t estimated_bytes = 0;
    std::chrono::steady_clock::time_point activated_at{};
};

struct ProfileBudgetPolicy {
    std::uint64_t memory_budget_bytes = 0;
    std::function<MemorySnapshot()> memory_reader = read_process_memory;
};

struct ProfileDiagnosticsSnapshot {
    std::uint64_t generation = 0;
    std::string profile_id;
    bool ready = false;
    bool warmed = false;
    double init_ms = 0.0;
    double warmup_ms = 0.0;
    std::string live_recipe;
    std::string offline_recipe;
    std::size_t retired_pinned_generations = 0;
    std::uint64_t failed_activations = 0;
    std::uint64_t rss_bytes = 0;
    std::uint64_t peak_rss_bytes = 0;
    std::uint64_t memory_budget_bytes = 0;
    bool within_budget = true;
};

class ProfileRegistry {
public:
    ProfileRegistry(ProfileGeneration initial, ProfileBudgetPolicy policy = {})
        : policy_(std::move(policy)) {
        if (!policy_.memory_reader) policy_.memory_reader = read_process_memory;
        if (!initial.live) throw RuntimeError("invalid_profile_generation");
        initial.generation = 1;
        initial.activated_at = std::chrono::steady_clock::now();
        active_ = std::make_shared<const ProfileGeneration>(std::move(initial));
    }

    std::shared_ptr<const ProfileGeneration> active() const {
        std::lock_guard lock(mutex_);
        return active_;
    }

    // Stages and validates a candidate profile outside the active lock.
    // On any loader failure or memory-budget violation, keeps the current
    // active generation untouched and increments failed_activations.
    std::shared_ptr<const ProfileGeneration> stage_and_activate(
        std::function<ProfileGeneration()> loader) {
        if (!loader) {
            std::lock_guard lock(mutex_);
            ++failed_activations_;
            throw RuntimeError("invalid_profile_loader");
        }
        ProfileGeneration candidate;
        try {
            candidate = loader();
        } catch (...) {
            std::lock_guard lock(mutex_);
            ++failed_activations_;
            throw;
        }
        if (!candidate.live) {
            std::lock_guard lock(mutex_);
            ++failed_activations_;
            throw RuntimeError("invalid_profile_generation");
        }
        const auto mem = policy_.memory_reader();
        if (policy_.memory_budget_bytes > 0 &&
            (mem.rss_bytes + candidate.estimated_bytes) > policy_.memory_budget_bytes) {
            std::lock_guard lock(mutex_);
            ++failed_activations_;
            throw RuntimeError("memory_budget_exceeded");
        }
        std::lock_guard lock(mutex_);
        prune_retired_locked();
        candidate.generation = ++next_generation_;
        candidate.activated_at = std::chrono::steady_clock::now();
        if (active_) retired_.push_back(active_);
        active_ = std::make_shared<const ProfileGeneration>(std::move(candidate));
        return active_;
    }

    // Prunes all retired generations whose in-flight Play/Save pins have released.
    // Returns the number of retired generations still pinned by in-flight work.
    std::size_t retire_under_pressure() {
        std::lock_guard lock(mutex_);
        prune_retired_locked();
        return retired_.size();
    }

    template <typename DescribeFn>
    ProfileDiagnosticsSnapshot diagnostics(DescribeFn&& describe_recipes) const {
        const auto mem = policy_.memory_reader();
        std::lock_guard lock(mutex_);
        prune_retired_locked();
        ProfileDiagnosticsSnapshot out;
        if (active_) {
            out.generation = active_->generation;
            out.profile_id = active_->profile_id;
            out.ready = active_->live != nullptr;
            out.warmed = active_->warmed;
            out.init_ms = active_->init_ms;
            out.warmup_ms = active_->warmup_ms;
            auto [live_r, off_r] = describe_recipes(*active_);
            out.live_recipe = std::move(live_r);
            out.offline_recipe = std::move(off_r);
        }
        out.retired_pinned_generations = retired_.size();
        out.failed_activations = failed_activations_;
        out.rss_bytes = mem.rss_bytes;
        out.peak_rss_bytes = mem.peak_rss_bytes;
        out.memory_budget_bytes = policy_.memory_budget_bytes;
        out.within_budget = (policy_.memory_budget_bytes == 0) ||
                            (mem.rss_bytes <= policy_.memory_budget_bytes);
        return out;
    }

private:
    void prune_retired_locked() const {
        std::erase_if(retired_, [](const std::weak_ptr<const ProfileGeneration>& w) {
            return w.expired();
        });
    }

    ProfileBudgetPolicy policy_;
    mutable std::mutex mutex_;
    std::uint64_t next_generation_ = 1;
    std::uint64_t failed_activations_ = 0;
    std::shared_ptr<const ProfileGeneration> active_;
    mutable std::vector<std::weak_ptr<const ProfileGeneration>> retired_;
};

} // namespace holos
