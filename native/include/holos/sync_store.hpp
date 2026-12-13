#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace holos {

inline constexpr std::string_view default_sync_owner_id = "deployment-owner-v1";
inline constexpr std::size_t sync_max_events_per_batch = 64;
inline constexpr std::size_t sync_max_request_bytes = 262144;
inline constexpr std::size_t sync_max_payload_bytes = 32768;
inline constexpr std::size_t sync_max_pull_limit = 256;
// Bounded pull response budget (384 KiB) kept comfortably below Reader's 512 KiB HTTP ceiling (#74).
inline constexpr std::size_t sync_max_pull_response_bytes = 393216;
// Generous safety cap for persisted sync history snapshots (64 MiB, #93).
inline constexpr std::size_t sync_max_snapshot_bytes = 64u * 1024u * 1024u;
// Maximum total persisted sync storage per owner across active state.json and cold history segments (512 MiB, #123).
inline constexpr std::size_t sync_max_owner_bytes = 512u * 1024u * 1024u;

bool valid_sync_owner_id(std::string_view id) noexcept;

struct SyncResponse {
    int status = 200;
    std::string body_json;
    std::string error_code;
};

struct SyncAnnotationSnapshotItem {
    std::string sync_id;
    std::string book_sha256;
    std::string edition_group_id;
    bool deleted = false;
    std::int64_t first_client_updated_at_ms = 0;
    std::int64_t first_server_received_at_ms = 0;
    std::int64_t client_updated_at_ms = 0;
    std::int64_t server_received_at_ms = 0;
    std::uint64_t last_server_seq = 0;
    std::string payload_json;
};

struct SyncAnnotationCheckpoint {
    std::uint64_t seq = 0;
    std::string event_sha256;
};

struct SyncAnnotationDelta {
    SyncAnnotationCheckpoint checkpoint;
    bool rebuild = false;
    std::vector<SyncAnnotationSnapshotItem> items;
};

// Owner-partitioned durable metadata sync store (#27).
// Storage layout matches C11's OwnerScopedStore contract:
//   <state_root>/owners/<owner_id>/sync/state.json (0700 dirs, 0600 files, O_NOFOLLOW, atomic rename)
//   <state_root>/owners/<owner_id>/sync/segments/seg-<first>-<last>.json (immutable rotated history)
//   <state_root>/owners/<owner_id>/sync/.generation
class SyncStore {
public:
    explicit SyncStore(
        std::filesystem::path state_root,
        std::size_t max_snapshot_bytes = sync_max_snapshot_bytes,
        std::size_t max_owner_bytes = sync_max_owner_bytes);
    ~SyncStore();
    SyncStore(const SyncStore&) = delete;
    SyncStore& operator=(const SyncStore&) = delete;

    const std::filesystem::path& state_root() const noexcept { return state_root_; }

    SyncResponse status(std::string_view owner_id = default_sync_owner_id);
    SyncResponse push_events(std::string_view owner_id, std::string_view request_body);
    SyncResponse pull_events(
        std::string_view owner_id,
        std::uint64_t since_seq,
        std::size_t limit = 100,
        std::size_t max_response_bytes = sync_max_pull_response_bytes);
    // Check continuity and take the corresponding incremental or full snapshot under the same lock.
    SyncAnnotationDelta snapshot_annotations_since(
        std::string_view owner_id,
        const std::optional<SyncAnnotationCheckpoint>& checkpoint);

private:
    struct OwnerLog;

    OwnerLog& load_owner_locked(const std::string& owner_id);
    void persist_owner_locked(const std::string& owner_id, OwnerLog& log);
    std::filesystem::path owner_sync_dir(const std::string& owner_id) const;

    std::filesystem::path state_root_;
    std::size_t max_snapshot_bytes_ = sync_max_snapshot_bytes;
    std::size_t max_owner_bytes_ = sync_max_owner_bytes;
    std::mutex mutex_;
    std::unordered_map<std::string, std::unique_ptr<OwnerLog>> owners_;
};

} // namespace holos
