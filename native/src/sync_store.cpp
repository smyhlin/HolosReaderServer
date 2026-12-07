#include "holos/sync_store.hpp"

#include "holos/owner_store.hpp"
#include "holos/runtime.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace holos {
namespace {

using Json = nlohmann::json;

std::int64_t now_epoch_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool valid_ascii_id(std::string_view s, std::size_t max_len = 128) noexcept {
    if (s.empty() || s.size() > max_len) return false;
    for (unsigned char c : s) {
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

bool valid_printable_utf8(std::string_view s, std::size_t max_len) noexcept {
    if (s.size() > max_len) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

bool valid_optional_sha256(std::string_view s) noexcept {
    if (s.empty()) return true;
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool valid_entity_type(std::string_view s) noexcept {
    return s == "position" || s == "bookmark" || s == "annotation";
}

bool valid_op(std::string_view s) noexcept {
    return s == "upsert" || s == "delete";
}

void ensure_dir_0700(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        std::filesystem::create_directories(dir, ec);
        if (ec) throw RuntimeError("sync_store_mkdir_failed");
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        throw RuntimeError("sync_store_not_directory");
    }
    if (::chmod(dir.c_str(), 0700) != 0) {
        throw RuntimeError("sync_store_chmod_failed");
    }
}

void write_file_atomic_0600(const std::filesystem::path& target, std::string_view content) {
    auto pending = target;
    pending += ".pending";
    ::unlink(pending.c_str());
    const int fd = ::open(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) throw RuntimeError("sync_store_open_pending_failed");
    const char* ptr = content.data();
    std::size_t remaining = content.size();
    while (remaining > 0) {
        const ssize_t n = ::write(fd, ptr, remaining);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(pending.c_str());
            throw RuntimeError("sync_store_write_failed");
        }
        ptr += n;
        remaining -= static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0 || ::fchmod(fd, 0600) != 0) {
        ::close(fd);
        ::unlink(pending.c_str());
        throw RuntimeError("sync_store_fsync_failed");
    }
    if (::close(fd) != 0) {
        ::unlink(pending.c_str());
        throw RuntimeError("sync_store_close_failed");
    }
    if (::rename(pending.c_str(), target.c_str()) != 0) {
        ::unlink(pending.c_str());
        throw RuntimeError("sync_store_rename_failed");
    }
}

std::optional<std::string> read_file_nofollow(
    const std::filesystem::path& path,
    std::size_t max_bytes = sync_max_snapshot_bytes) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw RuntimeError("sync_store_read_open_failed");
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        throw RuntimeError("sync_store_read_open_failed");
    }
    std::string out;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            throw RuntimeError("sync_store_read_failed");
        }
        if (n == 0) break;
        if (out.size() + static_cast<std::size_t>(n) > max_bytes) {
            ::close(fd);
            throw RuntimeError("sync_store_snapshot_too_large");
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

} // namespace

bool valid_sync_owner_id(std::string_view id) noexcept {
    return valid_owner_id(id);
}

struct SyncStore::OwnerLog {
    std::uint64_t latest_seq = 0;
    std::uint64_t generation = 0;
    // Keyed by "<entityType>:<syncId>"
    std::unordered_map<std::string, Json> entities;
    // Append-only committed events ordered by serverSeq
    std::vector<Json> events;
    // Keyed by eventId -> original EventResult JSON
    std::unordered_map<std::string, Json> applied_events;
};

SyncStore::SyncStore(std::filesystem::path state_root) : state_root_(std::move(state_root)) {
    if (state_root_.empty()) throw RuntimeError("sync_state_root_empty");
    ensure_dir_0700(state_root_);
    ensure_dir_0700(state_root_ / "owners");
}

SyncStore::~SyncStore() = default;

std::filesystem::path SyncStore::owner_sync_dir(const std::string& owner_id) const {
    return state_root_ / "owners" / owner_id / "sync";
}

SyncStore::OwnerLog& SyncStore::load_owner_locked(const std::string& owner_id) {
    auto it = owners_.find(owner_id);
    if (it != owners_.end()) return *it->second;

    auto log = std::make_unique<OwnerLog>();
    // Ensure owner directory hierarchy exists with 0700 permissions via OwnerScopedStore,
    // then read state.json directly using our 64 MiB safety ceiling so valid acknowledged
    // histories > 4 MiB remain readable after restart (#93).
    OwnerStoreRoot store_root(state_root_);
    (void)store_root.for_owner_id(owner_id, "sync");
    const auto state_path = owner_sync_dir(owner_id) / "state.json";
    if (const auto raw = read_file_nofollow(state_path, sync_max_snapshot_bytes)) {
        const auto parsed = Json::parse(*raw, nullptr, false);
        // Reject damaged/corrupt snapshots instead of resetting and overwriting the owner log (#91).
        if (!parsed.is_object() ||
            !parsed.contains("schemaVersion") || !parsed["schemaVersion"].is_number_integer() ||
            parsed["schemaVersion"].get<int>() != 1 ||
            !parsed.contains("latestSeq") || !parsed["latestSeq"].is_number_unsigned() ||
            !parsed.contains("entities") || !parsed["entities"].is_object() ||
            !parsed.contains("events") || !parsed["events"].is_array() ||
            !parsed.contains("appliedEvents") || !parsed["appliedEvents"].is_object()) {
            throw RuntimeError("sync_store_corrupt_snapshot");
        }
        log->latest_seq = parsed["latestSeq"].get<std::uint64_t>();
        log->generation = parsed.value("generation", std::uint64_t{0});
        for (const auto& [k, v] : parsed["entities"].items()) {
            if (!v.is_object()) throw RuntimeError("sync_store_corrupt_snapshot");
            log->entities.emplace(k, v);
        }
        for (const auto& ev : parsed["events"]) {
            if (!ev.is_object()) throw RuntimeError("sync_store_corrupt_snapshot");
            log->events.push_back(ev);
        }
        for (const auto& [k, v] : parsed["appliedEvents"].items()) {
            if (!v.is_object()) throw RuntimeError("sync_store_corrupt_snapshot");
            log->applied_events.emplace(k, v);
        }
    }
    auto* ptr = log.get();
    owners_.emplace(owner_id, std::move(log));
    return *ptr;
}

void SyncStore::persist_owner_locked(const std::string& owner_id, const OwnerLog& log) {
    OwnerStoreRoot store_root(state_root_);
    OwnerScopedStore scoped = store_root.for_owner_id(owner_id, "sync");

    Json entities_obj = Json::object();
    for (const auto& [k, v] : log.entities) entities_obj[k] = v;
    Json applied_obj = Json::object();
    for (const auto& [k, v] : log.applied_events) applied_obj[k] = v;

    Json root{
        {"schemaVersion", 1},
        {"ownerId", owner_id},
        {"latestSeq", log.latest_seq},
        {"generation", log.generation},
        {"entities", std::move(entities_obj)},
        {"events", log.events},
        {"appliedEvents", std::move(applied_obj)},
    };
    const std::string serialized = root.dump();
    if (serialized.size() > sync_max_snapshot_bytes) {
        throw RuntimeError("sync_store_snapshot_too_large");
    }
    write_file_atomic_0600(owner_sync_dir(owner_id) / "state.json", serialized);
    (void)scoped.bump_generation();
}

SyncResponse SyncStore::status(std::string_view owner_id_sv) {
    if (!valid_sync_owner_id(owner_id_sv)) return {400, {}, "invalid_owner_id"};
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string owner_id(owner_id_sv);
    try {
        const auto& log = load_owner_locked(owner_id);

        std::size_t positions = 0, bookmarks = 0, annotations = 0, tombstones = 0;
        for (const auto& [_, ent] : log.entities) {
            const bool del = ent.value("deleted", false);
            if (del) {
                ++tombstones;
                continue;
            }
            const auto type = ent.value("entityType", std::string{});
            if (type == "position") ++positions;
            else if (type == "bookmark") ++bookmarks;
            else if (type == "annotation") ++annotations;
        }

        Json out{
            {"apiVersion", 1},
            {"ownerId", owner_id},
            {"latestSeq", log.latest_seq},
            {"generation", log.generation},
            {"maxPullResponseBytes", sync_max_pull_response_bytes},
            {"entityCounts", {
                {"positions", positions},
                {"bookmarks", bookmarks},
                {"annotations", annotations},
                {"tombstones", tombstones},
            }},
        };
        return {200, out.dump(), {}};
    } catch (const RuntimeError& e) {
        return {503, {}, e.what()};
    }
}

SyncResponse SyncStore::pull_events(
    std::string_view owner_id_sv,
    std::uint64_t since_seq,
    std::size_t limit,
    std::size_t max_response_bytes) {
    if (!valid_sync_owner_id(owner_id_sv)) return {400, {}, "invalid_owner_id"};
    if (limit == 0) limit = 100;
    if (limit > sync_max_pull_limit) limit = sync_max_pull_limit;
    if (max_response_bytes == 0) max_response_bytes = sync_max_pull_response_bytes;

    std::lock_guard<std::mutex> lock(mutex_);
    const std::string owner_id(owner_id_sv);
    try {
        const auto& log = load_owner_locked(owner_id);

        // Compute exact JSON envelope overhead so the serialized page never exceeds
        // max_response_bytes when returning > 1 event (while always allowing at least
        // 1 valid event so forward progress is guaranteed, #74).
        const Json empty_envelope{
            {"since", since_seq},
            {"latestSeq", log.latest_seq},
            {"hasMore", true},
            {"events", Json::array()},
        };
        std::size_t current_bytes = empty_envelope.dump().size();

        Json events_out = Json::array();
        bool has_more = false;
        for (const auto& ev : log.events) {
            const auto seq = ev.value("serverSeq", std::uint64_t{0});
            if (seq <= since_seq) continue;
            if (events_out.size() >= limit) {
                has_more = true;
                break;
            }
            const std::size_t ev_bytes = ev.dump().size() + (events_out.empty() ? 0u : 1u);
            if (!events_out.empty() && current_bytes + ev_bytes > max_response_bytes) {
                has_more = true;
                break;
            }
            current_bytes += ev_bytes;
            events_out.push_back(ev);
        }

        Json out{
            {"since", since_seq},
            {"latestSeq", log.latest_seq},
            {"hasMore", has_more},
            {"events", std::move(events_out)},
        };
        return {200, out.dump(), {}};
    } catch (const RuntimeError& e) {
        return {503, {}, e.what()};
    }
}

SyncResponse SyncStore::push_events(std::string_view owner_id_sv, std::string_view request_body) {
    if (!valid_sync_owner_id(owner_id_sv)) return {400, {}, "invalid_owner_id"};
    if (request_body.empty() || request_body.size() > sync_max_request_bytes) {
        return {400, {}, "invalid_sync_request"};
    }
    const auto req = Json::parse(request_body, nullptr, false);
    if (!req.is_object()) return {400, {}, "invalid_json"};

    if (!req.contains("deviceId") || !req["deviceId"].is_string()) return {400, {}, "missing_device_id"};
    const auto device_id = req["deviceId"].get<std::string>();
    if (!valid_ascii_id(device_id, 128)) return {400, {}, "invalid_device_id"};

    std::string device_label;
    if (req.contains("deviceLabel") && !req["deviceLabel"].is_null()) {
        if (!req["deviceLabel"].is_string()) return {400, {}, "invalid_device_label"};
        device_label = req["deviceLabel"].get<std::string>();
        if (!valid_printable_utf8(device_label, 128)) return {400, {}, "invalid_device_label"};
    }

    if (!req.contains("events") || !req["events"].is_array()) return {400, {}, "missing_events"};
    const auto& events_in = req["events"];
    if (events_in.size() > sync_max_events_per_batch) return {400, {}, "too_many_events"};

    // Validate entire batch up front so malformed batches never partially mutate state.
    for (const auto& ev : events_in) {
        if (!ev.is_object()) return {400, {}, "invalid_event"};
        if (!ev.contains("eventId") || !ev["eventId"].is_string() ||
            !valid_ascii_id(ev["eventId"].get<std::string>(), 128)) {
            return {400, {}, "invalid_event_id"};
        }
        if (!ev.contains("entityType") || !ev["entityType"].is_string() ||
            !valid_entity_type(ev["entityType"].get<std::string>())) {
            return {400, {}, "invalid_entity_type"};
        }
        if (!ev.contains("syncId") || !ev["syncId"].is_string() ||
            !valid_ascii_id(ev["syncId"].get<std::string>(), 128)) {
            return {400, {}, "invalid_sync_id"};
        }
        if (!ev.contains("op") || !ev["op"].is_string() ||
            !valid_op(ev["op"].get<std::string>())) {
            return {400, {}, "invalid_op"};
        }
        if (!ev.contains("baseRevision") || !ev["baseRevision"].is_number_integer() ||
            ev["baseRevision"].get<std::int64_t>() < 0) {
            return {400, {}, "invalid_base_revision"};
        }
        if (ev.contains("bookSha256") && !ev["bookSha256"].is_null()) {
            if (!ev["bookSha256"].is_string() || !valid_optional_sha256(ev["bookSha256"].get<std::string>())) {
                return {400, {}, "invalid_book_sha256"};
            }
        }
        if (!ev.contains("editionGroupId") || !ev["editionGroupId"].is_string() ||
            ev["editionGroupId"].get<std::string>().empty() ||
            !valid_printable_utf8(ev["editionGroupId"].get<std::string>(), 256)) {
            return {400, {}, "invalid_edition_group_id"};
        }
        const auto op = ev["op"].get<std::string>();
        if (op == "upsert") {
            if (!ev.contains("payload") || !ev["payload"].is_object()) return {400, {}, "missing_payload"};
            if (ev["payload"].dump().size() > sync_max_payload_bytes) return {400, {}, "payload_too_large"};
        } else if (ev.contains("payload") && !ev["payload"].is_null()) {
            if (!ev["payload"].is_object()) return {400, {}, "invalid_payload"};
            if (ev["payload"].dump().size() > sync_max_payload_bytes) return {400, {}, "payload_too_large"};
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const std::string owner_id(owner_id_sv);
    try {
        auto& committed_log = load_owner_locked(owner_id);
        // Stage mutations on a candidate copy so a persistence failure NEVER leaves
        // volatile events or applied_events receipts in memory (#90).
        OwnerLog candidate = committed_log;

        Json results = Json::array();
        bool dirty = false;
        const auto received_ms = now_epoch_ms();

        for (const auto& ev : events_in) {
            const auto event_id = ev["eventId"].get<std::string>();
            const auto entity_type = ev["entityType"].get<std::string>();
            const auto sync_id = ev["syncId"].get<std::string>();
            const auto op = ev["op"].get<std::string>();
            const auto base_rev = static_cast<std::uint64_t>(ev["baseRevision"].get<std::int64_t>());
            const auto book_sha = ev.contains("bookSha256") && ev["bookSha256"].is_string()
                ? ev["bookSha256"].get<std::string>() : std::string{};
            const auto edition_group = ev["editionGroupId"].get<std::string>();
            const auto client_updated_ms = ev.contains("clientUpdatedAtMs") && ev["clientUpdatedAtMs"].is_number_integer()
                ? ev["clientUpdatedAtMs"].get<std::int64_t>() : std::int64_t{0};
            const Json payload = (ev.contains("payload") && ev["payload"].is_object())
                ? ev["payload"] : Json::object();

            // Idempotent retry check: preserve conflict receipts verbatim (#75),
            // and return "duplicate" only for previously applied events.
            if (const auto dup = candidate.applied_events.find(event_id); dup != candidate.applied_events.end()) {
                Json replay = dup->second;
                if (replay.value("status", std::string{}) != "conflict") {
                    replay["status"] = "duplicate";
                }
                results.push_back(std::move(replay));
                continue;
            }

            const std::string entity_key = entity_type + ":" + sync_id;
            auto ent_it = candidate.entities.find(entity_key);
            const std::uint64_t current_rev = (ent_it != candidate.entities.end())
                ? ent_it->second.value("revision", std::uint64_t{0}) : std::uint64_t{0};

            if (base_rev == current_rev) {
                const std::uint64_t new_rev = current_rev + 1;
                const std::uint64_t seq = ++candidate.latest_seq;
                ++candidate.generation;

                Json entity_record{
                    {"entityType", entity_type},
                    {"syncId", sync_id},
                    {"bookSha256", book_sha},
                    {"editionGroupId", edition_group},
                    {"revision", new_rev},
                    {"deleted", op == "delete"},
                    {"deviceId", device_id},
                    {"deviceLabel", device_label},
                    {"clientUpdatedAtMs", client_updated_ms},
                    {"serverReceivedAtMs", received_ms},
                    {"lastServerSeq", seq},
                    {"payload", payload},
                };
                candidate.entities[entity_key] = entity_record;

                Json log_event{
                    {"serverSeq", seq},
                    {"eventId", event_id},
                    {"deviceId", device_id},
                    {"deviceLabel", device_label},
                    {"entityType", entity_type},
                    {"syncId", sync_id},
                    {"bookSha256", book_sha},
                    {"editionGroupId", edition_group},
                    {"op", op},
                    {"revision", new_rev},
                    {"clientUpdatedAtMs", client_updated_ms},
                    {"serverReceivedAtMs", received_ms},
                    {"payload", payload},
                };
                candidate.events.push_back(std::move(log_event));

                Json res{
                    {"eventId", event_id},
                    {"entityType", entity_type},
                    {"syncId", sync_id},
                    {"status", "applied"},
                    {"serverSeq", seq},
                    {"revision", new_rev},
                };
                candidate.applied_events[event_id] = res;
                results.push_back(std::move(res));
                dirty = true;
            } else {
                // Causal conflict without wall-clock auto-win: do NOT overwrite current revision.
                Json res{
                    {"eventId", event_id},
                    {"entityType", entity_type},
                    {"syncId", sync_id},
                    {"status", "conflict"},
                    {"serverSeq", ent_it != candidate.entities.end() ? ent_it->second.value("lastServerSeq", std::uint64_t{0}) : std::uint64_t{0}},
                    {"revision", current_rev},
                };
                if (ent_it != candidate.entities.end()) {
                    res["serverEntity"] = ent_it->second;
                }
                candidate.applied_events[event_id] = res;
                results.push_back(std::move(res));
                dirty = true;
            }
        }

        if (dirty) {
            persist_owner_locked(owner_id, candidate);
            committed_log = std::move(candidate);
        }

        Json out{
            {"latestSeq", committed_log.latest_seq},
            {"results", std::move(results)},
        };
        return {200, out.dump(), {}};
    } catch (const RuntimeError& e) {
        return {503, {}, e.what()};
    }
}

} // namespace holos
