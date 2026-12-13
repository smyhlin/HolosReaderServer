#include "holos/sync_store.hpp"

#include "holos/owner_store.hpp"
#include "holos/runtime.hpp"

#include <nlohmann/json.hpp>
#include <openssl/sha.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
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

Json read_segment_events(const std::filesystem::path& path, std::size_t max_bytes) {
    const auto raw = read_file_nofollow(path, max_bytes);
    if (!raw) throw RuntimeError("sync_store_corrupt_snapshot");
    auto segment = Json::parse(*raw, nullptr, false);
    if (!segment.is_object() || !segment.contains("events") || !segment["events"].is_array()) {
        throw RuntimeError("sync_store_corrupt_snapshot");
    }
    return std::move(segment["events"]);
}

std::string event_sha256(const Json& event) {
    const auto bytes = event.dump();
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
    static constexpr char hex[] = "0123456789abcdef";
    std::string result(2 * SHA256_DIGEST_LENGTH, '\0');
    for (std::size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        result[2 * i] = hex[digest[i] >> 4];
        result[2 * i + 1] = hex[digest[i] & 0x0f];
    }
    return result;
}

std::uint64_t event_seq(const Json& event) {
    return event.value("serverSeq", std::uint64_t{0});
}

template<class Events>
const Json* find_event(const Events& events, std::uint64_t seq) {
    const auto it = std::lower_bound(events.begin(), events.end(), seq,
        [](const Json& event, std::uint64_t needle) { return event_seq(event) < needle; });
    return it != events.end() && event_seq(*it) == seq ? &*it : nullptr;
}

bool valid_segment_filename(std::string_view name) noexcept {
    if (!name.starts_with("seg-") || !name.ends_with(".json")) return false;
    const auto inner = name.substr(4, name.size() - 9);
    const auto dash = inner.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 >= inner.size()) return false;
    const auto a = inner.substr(0, dash);
    const auto b = inner.substr(dash + 1);
    auto all_digits = [](std::string_view s) noexcept {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    };
    return all_digits(a) && all_digits(b);
}

void cleanup_files(const std::vector<std::filesystem::path>& paths) noexcept {
    for (const auto& p : paths) {
        ::unlink(p.c_str());
    }
}

} // namespace

bool valid_sync_owner_id(std::string_view id) noexcept {
    return valid_owner_id(id);
}

struct SyncStore::OwnerLog {
    struct SegmentMeta {
        std::string file;
        std::uint64_t first_seq = 0;
        std::uint64_t last_seq = 0;
        std::uint64_t bytes = 0;
    };

    std::uint64_t latest_seq = 0;
    std::uint64_t generation = 0;
    // Keyed by "<entityType>:<syncId>"
    std::unordered_map<std::string, Json> entities;
    // Active tail of append-only committed events ordered by serverSeq
    std::vector<Json> events;
    // Keyed by eventId -> original EventResult JSON (active in state.json)
    std::unordered_map<std::string, Json> active_applied_events;
    // Keyed by eventId -> original EventResult JSON (archived in immutable cold segments)
    std::unordered_map<std::string, Json> archived_applied_events;
    // Ordered immutable cold history segments under segments/
    std::vector<SegmentMeta> segments;
    // Memoizes a checkpoint from the immutable committed events, not the best-effort generation marker.
    SyncAnnotationCheckpoint annotation_checkpoint;
};

SyncStore::SyncStore(
    std::filesystem::path state_root,
    std::size_t max_snapshot_bytes,
    std::size_t max_owner_bytes)
    : state_root_(std::move(state_root)),
      max_snapshot_bytes_(max_snapshot_bytes),
      max_owner_bytes_(std::max(max_owner_bytes, max_snapshot_bytes)) {
    if (state_root_.empty()) throw RuntimeError("sync_state_root_empty");
    if (max_snapshot_bytes_ < 1024) throw RuntimeError("sync_max_snapshot_invalid");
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
    const auto sync_dir = owner_sync_dir(owner_id);
    const auto state_path = sync_dir / "state.json";
    if (const auto raw = read_file_nofollow(state_path, max_snapshot_bytes_)) {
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
            log->active_applied_events.emplace(k, v);
        }
        if (parsed.contains("segments")) {
            if (!parsed["segments"].is_array()) throw RuntimeError("sync_store_corrupt_snapshot");
            std::uint64_t prev_last = 0;
            for (const auto& sm : parsed["segments"]) {
                if (!sm.is_object() ||
                    !sm.contains("file") || !sm["file"].is_string() ||
                    !sm.contains("firstSeq") || !sm["firstSeq"].is_number_unsigned() ||
                    !sm.contains("lastSeq") || !sm["lastSeq"].is_number_unsigned()) {
                    throw RuntimeError("sync_store_corrupt_snapshot");
                }
                OwnerLog::SegmentMeta meta;
                meta.file = sm["file"].get<std::string>();
                meta.first_seq = sm["firstSeq"].get<std::uint64_t>();
                meta.last_seq = sm["lastSeq"].get<std::uint64_t>();
                meta.bytes = sm.value("bytes", std::uint64_t{0});
                if (!valid_segment_filename(meta.file) || meta.first_seq == 0 ||
                    meta.last_seq < meta.first_seq || meta.first_seq <= prev_last ||
                    meta.last_seq > log->latest_seq) {
                    throw RuntimeError("sync_store_corrupt_snapshot");
                }
                prev_last = meta.last_seq;
                const auto seg_raw = read_file_nofollow(sync_dir / "segments" / meta.file, max_snapshot_bytes_);
                if (!seg_raw) throw RuntimeError("sync_store_corrupt_snapshot");
                const auto seg_doc = Json::parse(*seg_raw, nullptr, false);
                if (!seg_doc.is_object() ||
                    !seg_doc.contains("schemaVersion") || !seg_doc["schemaVersion"].is_number_integer() ||
                    seg_doc["schemaVersion"].get<int>() != 1 ||
                    !seg_doc.contains("firstSeq") || !seg_doc["firstSeq"].is_number_unsigned() ||
                    seg_doc["firstSeq"].get<std::uint64_t>() != meta.first_seq ||
                    !seg_doc.contains("lastSeq") || !seg_doc["lastSeq"].is_number_unsigned() ||
                    seg_doc["lastSeq"].get<std::uint64_t>() != meta.last_seq ||
                    !seg_doc.contains("events") || !seg_doc["events"].is_array() ||
                    !seg_doc.contains("appliedEvents") || !seg_doc["appliedEvents"].is_object()) {
                    throw RuntimeError("sync_store_corrupt_snapshot");
                }
                for (const auto& ev : seg_doc["events"]) {
                    if (!ev.is_object()) throw RuntimeError("sync_store_corrupt_snapshot");
                }
                for (const auto& [k, v] : seg_doc["appliedEvents"].items()) {
                    if (!v.is_object()) throw RuntimeError("sync_store_corrupt_snapshot");
                    log->archived_applied_events.emplace(k, v);
                }
                if (meta.bytes == 0) meta.bytes = static_cast<std::uint64_t>(seg_raw->size());
                log->segments.push_back(std::move(meta));
            }
            if (!log->segments.empty() && !log->events.empty()) {
                const auto first_active_seq = log->events.front().value("serverSeq", std::uint64_t{0});
                if (first_active_seq <= log->segments.back().last_seq) {
                    throw RuntimeError("sync_store_corrupt_snapshot");
                }
            }
        }
    }
    auto* ptr = log.get();
    owners_.emplace(owner_id, std::move(log));
    return *ptr;
}

void SyncStore::persist_owner_locked(const std::string& owner_id, OwnerLog& log) {
    OwnerStoreRoot store_root(state_root_);
    OwnerScopedStore scoped = store_root.for_owner_id(owner_id, "sync");
    const auto sync_dir = owner_sync_dir(owner_id);

    auto serialize_state = [&]() -> std::string {
        Json entities_obj = Json::object();
        for (const auto& [k, v] : log.entities) entities_obj[k] = v;
        Json applied_obj = Json::object();
        for (const auto& [k, v] : log.active_applied_events) applied_obj[k] = v;
        Json root{
            {"schemaVersion", 1},
            {"ownerId", owner_id},
            {"latestSeq", log.latest_seq},
            {"generation", log.generation},
            {"entities", std::move(entities_obj)},
            {"events", log.events},
            {"appliedEvents", std::move(applied_obj)},
        };
        if (!log.segments.empty()) {
            Json segs = Json::array();
            for (const auto& s : log.segments) {
                segs.push_back({
                    {"file", s.file},
                    {"firstSeq", s.first_seq},
                    {"lastSeq", s.last_seq},
                    {"bytes", s.bytes},
                });
            }
            root["segments"] = std::move(segs);
        }
        return root.dump();
    };

    std::size_t archived_bytes = 0;
    for (const auto& s : log.segments) archived_bytes += static_cast<std::size_t>(s.bytes);

    std::string serialized = serialize_state();
    std::vector<std::filesystem::path> staged_segments;

    try {
        while (serialized.size() > max_snapshot_bytes_ && !log.events.empty()) {
            const std::size_t seg_budget = std::max<std::size_t>(2048, max_snapshot_bytes_ / 2);
            const std::size_t max_take = std::max<std::size_t>(1, log.events.size() / 2);
            Json seg_events = Json::array();
            std::size_t approx_bytes = 128;
            std::size_t take = 0;
            while (take < log.events.size()) {
                const std::size_t ev_bytes = log.events[take].dump().size() + 1;
                if (take > 0 && (take >= max_take || approx_bytes + ev_bytes > seg_budget)) break;
                seg_events.push_back(log.events[take]);
                approx_bytes += ev_bytes;
                ++take;
            }
            const auto first_seq = seg_events.front().value("serverSeq", std::uint64_t{0});
            const auto last_seq = seg_events.back().value("serverSeq", std::uint64_t{0});
            if (first_seq == 0 || last_seq < first_seq) {
                throw RuntimeError("sync_store_corrupt_snapshot");
            }

            Json seg_applied = Json::object();
            std::vector<std::string> moved_receipt_keys;
            std::size_t receipt_bytes = 0;
            for (const auto& [ev_id, receipt] : log.active_applied_events) {
                if (receipt.value("serverSeq", std::uint64_t{0}) <= last_seq) {
                    const std::size_t entry_bytes = ev_id.size() + receipt.dump().size() + 6;
                    if (approx_bytes + receipt_bytes + entry_bytes <= max_snapshot_bytes_) {
                        seg_applied[ev_id] = receipt;
                        moved_receipt_keys.push_back(ev_id);
                        receipt_bytes += entry_bytes;
                    }
                }
            }

            Json seg_doc{
                {"schemaVersion", 1},
                {"firstSeq", first_seq},
                {"lastSeq", last_seq},
                {"events", std::move(seg_events)},
                {"appliedEvents", std::move(seg_applied)},
            };
            const std::string seg_serialized = seg_doc.dump();
            if (seg_serialized.size() > max_snapshot_bytes_ ||
                archived_bytes + seg_serialized.size() > max_owner_bytes_) {
                throw RuntimeError("sync_storage_full");
            }

            const auto seg_dir = sync_dir / "segments";
            ensure_dir_0700(seg_dir);
            const std::string seg_name = "seg-" + std::to_string(first_seq) + "-" + std::to_string(last_seq) + ".json";
            const auto seg_path = seg_dir / seg_name;
            write_file_atomic_0600(seg_path, seg_serialized);
            staged_segments.push_back(seg_path);

            log.segments.push_back(OwnerLog::SegmentMeta{
                seg_name, first_seq, last_seq, static_cast<std::uint64_t>(seg_serialized.size())});
            archived_bytes += seg_serialized.size();
            log.events.erase(log.events.begin(), log.events.begin() + static_cast<std::ptrdiff_t>(take));
            for (const auto& k : moved_receipt_keys) {
                auto it = log.active_applied_events.find(k);
                if (it != log.active_applied_events.end()) {
                    log.archived_applied_events.emplace(k, std::move(it->second));
                    log.active_applied_events.erase(it);
                }
            }
            serialized = serialize_state();
        }

        if (serialized.size() > max_snapshot_bytes_ ||
            archived_bytes + serialized.size() > max_owner_bytes_) {
            throw RuntimeError("sync_storage_full");
        }

        write_file_atomic_0600(sync_dir / "state.json", serialized);
    } catch (...) {
        cleanup_files(staged_segments);
        throw;
    }

    // state.json is the single durable commit point (#122); .generation is an auxiliary cache marker.
    try {
        (void)scoped.bump_generation();
    } catch (...) {
    }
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
            {"archivedSegments", log.segments.size()},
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
        // Budget with hasMore=false (1 byte longer than true) so a final page at the
        // exact byte ceiling never overflows (#154).
        const Json empty_envelope{
            {"since", since_seq},
            {"latestSeq", log.latest_seq},
            {"hasMore", false},
            {"events", Json::array()},
        };
        std::size_t current_bytes = empty_envelope.dump().size();

        Json events_out = Json::array();
        bool has_more = false;
        auto append_events = [&](const auto& seq_events) {
            for (const auto& ev : seq_events) {
                const auto seq = ev.value("serverSeq", std::uint64_t{0});
                if (seq <= since_seq) continue;
                if (events_out.size() >= limit) {
                    has_more = true;
                    return false;
                }
                const std::size_t ev_bytes = ev.dump().size() + (events_out.empty() ? 0u : 1u);
                if (!events_out.empty() && current_bytes + ev_bytes > max_response_bytes) {
                    has_more = true;
                    return false;
                }
                current_bytes += ev_bytes;
                events_out.push_back(ev);
            }
            return true;
        };

        if (!log.segments.empty() && since_seq < log.segments.back().last_seq) {
            const auto seg_dir = owner_sync_dir(owner_id) / "segments";
            for (const auto& seg : log.segments) {
                if (seg.last_seq <= since_seq) continue;
                if (!append_events(read_segment_events(seg_dir / seg.file, max_snapshot_bytes_))) break;
            }
        }
        if (!has_more) {
            (void)append_events(log.events);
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
            const Json* existing_receipt = nullptr;
            if (const auto dup = candidate.active_applied_events.find(event_id);
                dup != candidate.active_applied_events.end()) {
                existing_receipt = &dup->second;
            } else if (const auto arch = candidate.archived_applied_events.find(event_id);
                       arch != candidate.archived_applied_events.end()) {
                existing_receipt = &arch->second;
            }
            if (existing_receipt != nullptr) {
                Json replay = *existing_receipt;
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

                std::int64_t first_client_ms = client_updated_ms;
                std::int64_t first_server_ms = received_ms;
                if (ent_it != candidate.entities.end()) {
                    if (ent_it->second.contains("firstClientUpdatedAtMs") ||
                        ent_it->second.contains("firstServerReceivedAtMs")) {
                        first_client_ms = ent_it->second.value("firstClientUpdatedAtMs", std::int64_t{0});
                        first_server_ms = ent_it->second.value("firstServerReceivedAtMs", std::int64_t{0});
                    } else {
                        // Legacy entity without persisted creation timestamps: recover from earliest journal revision (#160).
                        bool recovered = false;
                        const auto sync_dir = owner_sync_dir(owner_id);
                        for (const auto& seg : candidate.segments) {
                            const auto seg_events = read_segment_events(
                                sync_dir / "segments" / seg.file, max_snapshot_bytes_);
                            for (const auto& sev : seg_events) {
                                if (sev.value("entityType", std::string{}) == entity_type &&
                                    sev.value("syncId", std::string{}) == sync_id) {
                                    first_client_ms = sev.value("clientUpdatedAtMs", std::int64_t{0});
                                    first_server_ms = sev.value("serverReceivedAtMs", std::int64_t{0});
                                    recovered = true;
                                    break;
                                }
                            }
                            if (recovered) break;
                        }
                        if (!recovered) {
                            for (const auto& aev : candidate.events) {
                                if (aev.value("entityType", std::string{}) == entity_type &&
                                    aev.value("syncId", std::string{}) == sync_id) {
                                    first_client_ms = aev.value("clientUpdatedAtMs", std::int64_t{0});
                                    first_server_ms = aev.value("serverReceivedAtMs", std::int64_t{0});
                                    recovered = true;
                                    break;
                                }
                            }
                        }
                        if (!recovered) {
                            first_client_ms = ent_it->second.value("clientUpdatedAtMs", std::int64_t{0});
                            first_server_ms = ent_it->second.value("serverReceivedAtMs", std::int64_t{0});
                        }
                    }
                }

                Json entity_record{
                    {"entityType", entity_type},
                    {"syncId", sync_id},
                    {"bookSha256", book_sha},
                    {"editionGroupId", edition_group},
                    {"revision", new_rev},
                    {"deleted", op == "delete"},
                    {"deviceId", device_id},
                    {"deviceLabel", device_label},
                    {"firstClientUpdatedAtMs", first_client_ms},
                    {"firstServerReceivedAtMs", first_server_ms},
                    {"clientUpdatedAtMs", client_updated_ms},
                    {"serverReceivedAtMs", received_ms},
                    {"lastServerSeq", seq},
                    {"payload", payload},
                };
                if (op == "delete" && payload.empty() && ent_it != candidate.entities.end()) {
                    if (ent_it->second.contains("lastLivePayload") &&
                        ent_it->second["lastLivePayload"].is_object() &&
                        !ent_it->second["lastLivePayload"].empty()) {
                        entity_record["lastLivePayload"] = ent_it->second["lastLivePayload"];
                    } else if (ent_it->second.contains("payload") &&
                               ent_it->second["payload"].is_object() &&
                               !ent_it->second["payload"].empty()) {
                        entity_record["lastLivePayload"] = ent_it->second["payload"];
                    }
                }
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
                candidate.active_applied_events[event_id] = res;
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
                candidate.active_applied_events[event_id] = res;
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
        const std::string_view code = e.what();
        if (code == "sync_storage_full" || code == "sync_store_snapshot_too_large") {
            return {507, {}, "sync_storage_full"};
        }
        return {503, {}, e.what()};
    }
}

SyncAnnotationDelta SyncStore::snapshot_annotations_since(
    std::string_view owner_id_sv,
    const std::optional<SyncAnnotationCheckpoint>& checkpoint) {
    if (!valid_sync_owner_id(owner_id_sv)) {
        throw RuntimeError("invalid_owner_id");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string owner_id(owner_id_sv);
    auto& log = load_owner_locked(owner_id);
    const auto hash_at = [&](std::uint64_t seq) -> std::string {
        const auto seg = std::lower_bound(log.segments.begin(), log.segments.end(), seq,
            [](const OwnerLog::SegmentMeta& segment, std::uint64_t needle) {
                return segment.last_seq < needle;
            });
        if (seg != log.segments.end() && seq >= seg->first_seq) {
            const auto events = read_segment_events(
                owner_sync_dir(owner_id) / "segments" / seg->file, max_snapshot_bytes_);
            if (const auto* event = find_event(events, seq)) return event_sha256(*event);
        } else if (const auto* event = find_event(log.events, seq)) {
            return event_sha256(*event);
        }
        return {};
    };

    SyncAnnotationDelta delta;
    // Derive the anchor from committed history, including stores written before projections had anchors.
    // Keep it cached while the owner log is open so normal reads don't reparse old segments.
    if (log.annotation_checkpoint.seq != log.latest_seq) {
        auto latest_hash = hash_at(log.latest_seq);
        if (latest_hash.empty()) throw RuntimeError("sync_store_corrupt_snapshot");
        // Verify the old cursor below before replacing a cached predecessor.
        delta.checkpoint = {log.latest_seq, std::move(latest_hash)};
    } else {
        delta.checkpoint = log.annotation_checkpoint;
    }
    delta.rebuild = !checkpoint || checkpoint->seq > log.latest_seq;
    if (!delta.rebuild && checkpoint->seq != 0) {
        const auto seq = checkpoint->seq;
        if (seq == delta.checkpoint.seq) {
            delta.rebuild = checkpoint->event_sha256 != delta.checkpoint.event_sha256;
        } else if (seq == log.annotation_checkpoint.seq) {
            delta.rebuild = checkpoint->event_sha256 != log.annotation_checkpoint.event_sha256;
        } else {
            const auto prior_hash = hash_at(seq);
            delta.rebuild = prior_hash.empty() || checkpoint->event_sha256 != prior_hash;
        }
    }
    if (log.annotation_checkpoint.seq != delta.checkpoint.seq) {
        log.annotation_checkpoint = delta.checkpoint;
    }

    const auto since_seq = delta.rebuild ? std::uint64_t{0} : checkpoint->seq;
    if (log.latest_seq == since_seq) return delta;

    // Identify legacy annotation entities lacking persisted creation timestamps (#160)
    // or deleted entities lacking persisted lastLivePayload (#167).
    std::unordered_map<std::string, std::pair<std::int64_t, std::int64_t>> legacy_created;
    std::unordered_set<std::string> missing_created;
    std::unordered_map<std::string, std::string> legacy_deleted_payload;
    std::unordered_set<std::string> missing_deleted_payload;
    for (const auto& [_, ent] : log.entities) {
        if (ent.value("entityType", std::string{}) != "annotation") continue;
        const auto last_seq = ent.value("lastServerSeq", std::uint64_t{0});
        if (last_seq <= since_seq) continue;
        const auto sid = ent.value("syncId", std::string{});
        if (!ent.contains("firstClientUpdatedAtMs") && !ent.contains("firstServerReceivedAtMs")) {
            missing_created.insert(sid);
        }
        const bool is_del = ent.value("deleted", false);
        const bool has_payload = ent.contains("payload") && ent["payload"].is_object() && !ent["payload"].empty();
        const bool has_last_live = ent.contains("lastLivePayload") && ent["lastLivePayload"].is_object() &&
            !ent["lastLivePayload"].empty();
        if (is_del && !has_payload && !has_last_live) {
            missing_deleted_payload.insert(sid);
        }
    }
    if (!missing_created.empty()) {
        const auto sync_dir = owner_sync_dir(owner_id);
        for (const auto& seg : log.segments) {
            if (legacy_created.size() == missing_created.size()) break;
            const auto seg_events = read_segment_events(
                sync_dir / "segments" / seg.file, max_snapshot_bytes_);
            for (const auto& sev : seg_events) {
                if (sev.value("entityType", std::string{}) != "annotation") continue;
                const auto sid = sev.value("syncId", std::string{});
                if (!missing_created.contains(sid) || legacy_created.contains(sid)) continue;
                legacy_created.emplace(sid, std::make_pair(
                    sev.value("clientUpdatedAtMs", std::int64_t{0}),
                    sev.value("serverReceivedAtMs", std::int64_t{0})));
                if (legacy_created.size() == missing_created.size()) break;
            }
        }
        if (legacy_created.size() < missing_created.size()) {
            for (const auto& aev : log.events) {
                if (aev.value("entityType", std::string{}) != "annotation") continue;
                const auto sid = aev.value("syncId", std::string{});
                if (!missing_created.contains(sid) || legacy_created.contains(sid)) continue;
                legacy_created.emplace(sid, std::make_pair(
                    aev.value("clientUpdatedAtMs", std::int64_t{0}),
                    aev.value("serverReceivedAtMs", std::int64_t{0})));
                if (legacy_created.size() == missing_created.size()) break;
            }
        }
    }
    if (!missing_deleted_payload.empty()) {
        const auto sync_dir = owner_sync_dir(owner_id);
        for (auto it = log.events.rbegin(); it != log.events.rend(); ++it) {
            if (legacy_deleted_payload.size() == missing_deleted_payload.size()) break;
            if (it->value("entityType", std::string{}) != "annotation") continue;
            const auto sid = it->value("syncId", std::string{});
            if (!missing_deleted_payload.contains(sid) || legacy_deleted_payload.contains(sid)) continue;
            if (it->contains("payload") && (*it)["payload"].is_object() && !(*it)["payload"].empty()) {
                legacy_deleted_payload.emplace(sid, (*it)["payload"].dump());
            }
        }
        for (auto sit = log.segments.rbegin(); sit != log.segments.rend(); ++sit) {
            if (legacy_deleted_payload.size() == missing_deleted_payload.size()) break;
            const auto seg_events = read_segment_events(
                sync_dir / "segments" / sit->file, max_snapshot_bytes_);
            for (auto it = seg_events.rbegin(); it != seg_events.rend(); ++it) {
                if (legacy_deleted_payload.size() == missing_deleted_payload.size()) break;
                if (it->value("entityType", std::string{}) != "annotation") continue;
                const auto sid = it->value("syncId", std::string{});
                if (!missing_deleted_payload.contains(sid) || legacy_deleted_payload.contains(sid)) continue;
                if (it->contains("payload") && (*it)["payload"].is_object() && !(*it)["payload"].empty()) {
                    legacy_deleted_payload.emplace(sid, (*it)["payload"].dump());
                }
            }
        }
    }

    for (const auto& [_, ent] : log.entities) {
        if (ent.value("entityType", std::string{}) != "annotation") continue;
        const auto last_seq = ent.value("lastServerSeq", std::uint64_t{0});
        if (last_seq <= since_seq) continue;
        SyncAnnotationSnapshotItem item;
        item.sync_id = ent.value("syncId", std::string{});
        item.book_sha256 = ent.value("bookSha256", std::string{});
        item.edition_group_id = ent.value("editionGroupId", std::string{});
        item.deleted = ent.value("deleted", false);
        item.client_updated_at_ms = ent.value("clientUpdatedAtMs", std::int64_t{0});
        item.server_received_at_ms = ent.value("serverReceivedAtMs", std::int64_t{0});
        if (ent.contains("firstClientUpdatedAtMs") || ent.contains("firstServerReceivedAtMs")) {
            item.first_client_updated_at_ms = ent.value("firstClientUpdatedAtMs", std::int64_t{0});
            item.first_server_received_at_ms = ent.value("firstServerReceivedAtMs", std::int64_t{0});
        } else if (const auto it = legacy_created.find(item.sync_id); it != legacy_created.end()) {
            item.first_client_updated_at_ms = it->second.first;
            item.first_server_received_at_ms = it->second.second;
        } else {
            item.first_client_updated_at_ms = item.client_updated_at_ms;
            item.first_server_received_at_ms = item.server_received_at_ms;
        }
        item.last_server_seq = last_seq;
        if (ent.contains("payload") && ent["payload"].is_object() && !ent["payload"].empty()) {
            item.payload_json = ent["payload"].dump();
        } else if (item.deleted && ent.contains("lastLivePayload") &&
                   ent["lastLivePayload"].is_object() && !ent["lastLivePayload"].empty()) {
            item.payload_json = ent["lastLivePayload"].dump();
        } else if (item.deleted) {
            if (const auto pit = legacy_deleted_payload.find(item.sync_id);
                pit != legacy_deleted_payload.end()) {
                item.payload_json = pit->second;
            } else {
                item.payload_json = "{}";
            }
        } else {
            item.payload_json = "{}";
        }
        delta.items.push_back(std::move(item));
    }
    std::sort(delta.items.begin(), delta.items.end(), [](const auto& a, const auto& b) {
        return a.last_server_seq < b.last_server_seq;
    });
    return delta;
}

} // namespace holos
