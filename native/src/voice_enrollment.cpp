#include "holos/voice_enrollment.hpp"

#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <map>
#include <mutex>

namespace holos {
namespace {

using Json = nlohmann::json;
constexpr auto encoder_digest = "31c2cd3a8b9d7849b7fd9c485f28b469148a71db4ee01362d93e720f5a881fc1";

struct File {
    explicit File(int fd) : fd(fd) {
        if (fd < 0) throw RuntimeError("voice_storage_unavailable");
    }
    ~File() { ::close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    const int fd;
};

std::string hex(std::span<const unsigned char> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (auto byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

bool is_hex(std::string_view key, std::size_t bytes) {
    return key.size() == bytes * 2 && key.find_first_not_of("0123456789abcdef") == key.npos;
}

std::string new_id() {
    std::array<unsigned char, 16> bytes;
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) throw RuntimeError("voice_id_generation_failed");
    return "holos-private-" + hex(bytes);
}

bool valid_id(std::string_view id) {
    return id.starts_with("holos-private-") && is_hex(id.substr(14), 16);
}

struct Record {
    std::string fingerprint;
    PrivateVoice voice;
    bool legacy_flat = false;
    std::uint64_t generation = 0;
};

struct OwnerBucket {
    std::map<std::string, Record, std::less<>> records;
    std::uint64_t generation = 0;
};

std::string voice_recipe(const SpeakerEmbedding& speaker) {
    std::string bytes = std::string("holos-private-voice-v1\n") + encoder_digest + '\n';
    for (float value : speaker.values()) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<char>(bits >> shift));
    }
    std::array<unsigned char, 32> digest;
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest.data());
    return "holos-custom-" + hex(digest);
}

void check_private_file(int fd, bool directory) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_uid != ::geteuid() || (st.st_mode & 0077) ||
        (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)))
        throw RuntimeError("voice_storage_requires_private_permissions");
}

int open_or_create_private_subdir(int parent_fd, const std::string& name) {
    if (::mkdirat(parent_fd, name.c_str(), 0700) != 0 && errno != EEXIST) {
        throw RuntimeError("voice_storage_unavailable");
    }
    int fd = ::openat(parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) throw RuntimeError("voice_storage_unavailable");
    try {
        check_private_file(fd, true);
    } catch (...) {
        ::close(fd);
        throw;
    }
    return fd;
}

Record read_record(int directory, const std::string& name, std::string_view expected_owner, bool legacy_flat) {
    File file(::openat(directory, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    check_private_file(file.fd, false);
    std::array<char, 8192> bytes;
    std::size_t used = 0;
    while (used < bytes.size()) {
        const ssize_t n = ::read(file.fd, bytes.data() + used, bytes.size() - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw RuntimeError("voice_storage_read_failed");
        if (!n) break;
        used += static_cast<std::size_t>(n);
    }
    if (used == bytes.size()) throw RuntimeError("invalid_voice_storage_record");
    auto json = Json::parse(bytes.data(), bytes.data() + used);
    if (json.at("version") != 1 || json.at("owner") != expected_owner || json.at("encoder") != encoder_digest)
        throw RuntimeError("unsupported_voice_storage_record");
    Record result{json.at("fingerprint").get<std::string>(), {json.at("id").get<std::string>(), {}, {}}, legacy_flat};
    if (!is_hex(result.fingerprint, 32) || !valid_id(result.voice.id))
        throw RuntimeError("invalid_voice_storage_record");
    if (json.contains("generation") && json.at("generation").is_number_unsigned()) {
        result.generation = json.at("generation").get<std::uint64_t>();
    }
    if (const auto& vector = json.at("vector"); !vector.is_null()) {
        result.voice.speaker = std::make_shared<SpeakerEmbedding>(vector.get<F32>());
        result.voice.recipe = voice_recipe(*result.voice.speaker);
    }
    return result;
}

void write_atomic_file(int directory, const std::string& filename, const std::string& temp,
                       std::string_view bytes, const VoiceEnrollment::Cancel& cancelled) {
    File file(::openat(directory, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    try {
        std::string_view remaining(bytes);
        while (!remaining.empty()) {
            const auto n = ::write(file.fd, remaining.data(), remaining.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw RuntimeError("voice_storage_write_failed");
            remaining.remove_prefix(static_cast<std::size_t>(n));
        }
        if (::fsync(file.fd) != 0) throw RuntimeError("voice_storage_write_failed");
        if (cancelled()) throw VoiceEnrollmentError(409, "voice_enrollment_cancelled");
        if (::renameat(directory, temp.c_str(), directory, filename.c_str()) != 0)
            throw RuntimeError("voice_storage_publish_failed");
    } catch (...) {
        ::unlinkat(directory, temp.c_str(), 0);
        throw;
    }
    ::fsync(directory);
}

void write_record(int directory, const std::string& key, std::string_view owner_id,
                  const Record& record, const VoiceEnrollment::Cancel& cancelled) {
    Json payload{
        {"version", 1},
        {"owner", owner_id},
        {"encoder", encoder_digest},
        {"fingerprint", record.fingerprint},
        {"id", record.voice.id},
        {"generation", record.generation},
    };
    if (record.voice.speaker) {
        const auto values = record.voice.speaker->values();
        payload["vector"] = F32(values.begin(), values.end());
    } else {
        payload["vector"] = nullptr;
    }
    write_atomic_file(directory, key + ".json", key + ".pending", payload.dump(), cancelled);
}

std::uint64_t read_generation(int directory) {
    const int raw_fd = ::openat(directory, ".generation", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (raw_fd < 0) {
        if (errno == ENOENT) return 0;
        throw RuntimeError("voice_storage_read_failed");
    }
    File file(raw_fd);
    check_private_file(file.fd, false);
    std::array<char, 64> buf{};
    std::size_t used = 0;
    while (used < buf.size()) {
        const ssize_t n = ::read(file.fd, buf.data() + used, buf.size() - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw RuntimeError("voice_storage_read_failed");
        if (n == 0) break;
        used += static_cast<std::size_t>(n);
    }
    try {
        return std::stoull(std::string(buf.data(), used));
    } catch (...) {
        return 0;
    }
}

void write_generation(int directory, std::uint64_t value) {
    ::unlinkat(directory, ".generation.pending", 0);
    write_atomic_file(directory, ".generation", ".generation.pending", std::to_string(value), [] { return false; });
}

void load_records_from_dir(int dir_fd, std::string_view owner_id, bool legacy_flat, OwnerBucket& bucket) {
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd/" + std::to_string(dir_fd))) {
        const auto name = entry.path().filename().string();
        if (name.size() <= 32) continue;
        const std::string_view key = std::string_view(name).substr(0, 32);
        if (!is_hex(key, 16)) continue;
        const auto suffix = std::string_view(name).substr(32);
        if (suffix == ".pending") {
            if (::unlinkat(dir_fd, name.c_str(), 0) != 0) throw RuntimeError("voice_storage_cleanup_failed");
        } else if (suffix == ".json") {
            bucket.records.emplace(std::string(key), read_record(dir_fd, name, owner_id, legacy_flat));
        }
    }
    std::uint64_t max_record_gen = 0;
    for (const auto& [k, rec] : bucket.records) {
        max_record_gen = std::max(max_record_gen, rec.generation);
    }
    const auto persisted = read_generation(dir_fd);
    bucket.generation = std::max({bucket.generation, persisted, max_record_gen});
    if (bucket.generation == 0 && !bucket.records.empty()) {
        bucket.generation = static_cast<std::uint64_t>(bucket.records.size());
    }
}

} // namespace

struct VoiceEnrollment::State {
    File directory;
    File lock_file;
    std::unique_ptr<VoiceEncoder> owned_encoder;
    Extractor extractor;
    std::mutex mutex, enrolling;
    std::map<std::string, OwnerBucket, std::less<>> owners;

    State(const std::filesystem::path& path, std::unique_ptr<VoiceEncoder> enc, Extractor ext)
        : directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)),
          lock_file(::openat(directory.fd, ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600)),
          owned_encoder(std::move(enc)),
          extractor(std::move(ext)) {
        check_private_file(directory.fd, true);
        check_private_file(lock_file.fd, false);
        if (::flock(lock_file.fd, LOCK_EX | LOCK_NB) != 0) throw RuntimeError("voice_storage_already_in_use");

        // 1. Load legacy single-owner flat records under default_single_owner_id.
        OwnerBucket legacy_bucket;
        load_records_from_dir(directory.fd, default_single_owner_id, true, legacy_bucket);
        if (!legacy_bucket.records.empty() || legacy_bucket.generation > 0) {
            owners.emplace(std::string(default_single_owner_id), std::move(legacy_bucket));
        }

        // 2. Load owner-partitioned records under <directory>/owners/<owner_id>/.
        const int owners_raw = ::openat(directory.fd, "owners", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (owners_raw >= 0) {
            File owners_dir(owners_raw);
            check_private_file(owners_dir.fd, true);
            for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd/" + std::to_string(owners_dir.fd))) {
                if (!entry.is_directory()) continue;
                const auto owner_name = entry.path().filename().string();
                if (!valid_owner_id(owner_name)) continue;
                File owner_dir(::openat(owners_dir.fd, owner_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                check_private_file(owner_dir.fd, true);
                auto& bucket = owners[owner_name];
                load_records_from_dir(owner_dir.fd, owner_name, false, bucket);
            }
        } else if (errno != ENOENT) {
            throw RuntimeError("voice_storage_unavailable");
        }
    }

    int target_dir_for_write(std::string_view owner_id, bool prefer_legacy_flat, std::unique_ptr<File>& holder) const {
        if (prefer_legacy_flat && owner_id == default_single_owner_id) {
            return directory.fd;
        }
        File owners_dir(open_or_create_private_subdir(directory.fd, "owners"));
        holder = std::make_unique<File>(open_or_create_private_subdir(owners_dir.fd, std::string(owner_id)));
        return holder->fd;
    }

    auto existing(OwnerBucket& bucket, std::string_view key, std::string_view fingerprint) {
        const auto found = bucket.records.find(key);
        if (found != bucket.records.end()) {
            if (found->second.fingerprint != fingerprint) throw VoiceEnrollmentError(409, "voice_enrollment_conflict");
            if (!found->second.voice.speaker) throw VoiceEnrollmentError(410, "private_voice_deleted");
        }
        return found;
    }
};

VoiceEnrollment::VoiceEnrollment(const std::filesystem::path& directory, const std::filesystem::path& model,
                                 const std::filesystem::path& ort) {
    auto enc = std::make_unique<VoiceEncoder>(model, ort);
    auto* raw_enc = enc.get();
    state_ = std::make_unique<State>(directory, std::move(enc),
                                     [raw_enc](std::string_view wav) { return raw_enc->extract(wav); });
}

VoiceEnrollment::VoiceEnrollment(const std::filesystem::path& directory, Extractor extractor)
    : state_(std::make_unique<State>(directory, nullptr, std::move(extractor))) {
    if (!state_->extractor) throw std::invalid_argument("voice_enrollment_extractor_required");
}

VoiceEnrollment::~VoiceEnrollment() = default;

std::vector<PrivateVoice> VoiceEnrollment::list(std::string_view owner_id) const {
    return snapshot(owner_id).voices;
}

std::uint64_t VoiceEnrollment::catalog_generation(std::string_view owner_id) const {
    if (!valid_owner_id(owner_id)) return 0;
    std::lock_guard lock(state_->mutex);
    const auto it = state_->owners.find(owner_id);
    return it == state_->owners.end() ? 0 : it->second.generation;
}

PrivateVoiceCatalogSnapshot VoiceEnrollment::snapshot(std::string_view owner_id) const {
    if (!valid_owner_id(owner_id)) return {};
    std::lock_guard lock(state_->mutex);
    const auto it = state_->owners.find(owner_id);
    if (it == state_->owners.end()) return {};
    PrivateVoiceCatalogSnapshot out;
    out.catalog_generation = it->second.generation;
    for (const auto& [key, record] : it->second.records) {
        if (record.voice.speaker) out.voices.push_back(record.voice);
    }
    return out;
}

PrivateVoice VoiceEnrollment::enroll(std::string_view key, std::string_view fingerprint, std::string_view wav,
                                     const Cancel& cancelled, std::string_view owner_id, std::size_t max_voices) {
    if (!valid_owner_id(owner_id)) throw VoiceEnrollmentError(400, "invalid_owner_id");
    if (!is_hex(key, 16) || !is_hex(fingerprint, 32)) throw VoiceEnrollmentError(400, "invalid_voice_enrollment_key");
    {
        std::lock_guard lock(state_->mutex);
        auto it = state_->owners.find(owner_id);
        if (it != state_->owners.end()) {
            const auto found = state_->existing(it->second, key, fingerprint);
            if (found != it->second.records.end()) return found->second.voice;
        }
    }
    std::unique_lock single(state_->enrolling, std::try_to_lock);
    if (!single.owns_lock()) throw VoiceEnrollmentError(503, "voice_encoder_busy");
    {
        std::lock_guard lock(state_->mutex);
        auto& bucket = state_->owners[std::string(owner_id)];
        const auto found = state_->existing(bucket, key, fingerprint);
        if (found != bucket.records.end()) return found->second.voice;
        const auto active_count = static_cast<std::size_t>(std::count_if(
            bucket.records.begin(), bucket.records.end(),
            [](const auto& item) { return bool(item.second.voice.speaker); }));
        if (active_count >= max_voices) throw VoiceEnrollmentError(409, "private_voice_limit");
    }
    if (cancelled()) throw VoiceEnrollmentError(409, "voice_enrollment_cancelled");
    auto speaker = std::make_shared<SpeakerEmbedding>(state_->extractor(wav));

    std::lock_guard lock(state_->mutex);
    auto& bucket = state_->owners[std::string(owner_id)];
    const bool use_legacy_flat = (owner_id == default_single_owner_id) &&
                                 (::faccessat(state_->directory.fd, "owners", F_OK, 0) != 0);
    const auto next_gen = bucket.generation + 1;
    Record record{std::string(fingerprint), {new_id(), speaker, voice_recipe(*speaker)}, use_legacy_flat, next_gen};
    const std::string owned_key(key);
    auto [where, inserted] = bucket.records.emplace(owned_key, std::move(record));
    if (!inserted) throw RuntimeError("voice_enrollment_state_error");
    std::unique_ptr<File> dir_holder;
    int target_fd = -1;
    try {
        target_fd = state_->target_dir_for_write(owner_id, use_legacy_flat, dir_holder);
        write_record(target_fd, owned_key, owner_id, where->second, cancelled);
    } catch (...) {
        bucket.records.erase(where);
        throw;
    }
    // Single atomic commit boundary: <key>.json (carrying next_gen) is durably published.
    bucket.generation = next_gen;
    try {
        write_generation(target_fd, bucket.generation);
    } catch (...) {
        // Best-effort cache file; startup recovers generation monotonically from committed records.
    }
    return where->second.voice;
}

bool VoiceEnrollment::erase(std::string_view id, std::string_view owner_id) {
    if (!valid_id(id) || !valid_owner_id(owner_id)) return false;
    std::lock_guard lock(state_->mutex);
    auto it = state_->owners.find(owner_id);
    if (it == state_->owners.end()) return false;
    auto& bucket = it->second;
    for (auto& [key, record] : bucket.records) {
        if (record.voice.id != id) continue;
        if (!record.voice.speaker) return true;
        const auto next_gen = bucket.generation + 1;
        const Record erased{record.fingerprint, {record.voice.id, {}, {}}, record.legacy_flat, next_gen};
        std::unique_ptr<File> dir_holder;
        const int target_fd = state_->target_dir_for_write(owner_id, record.legacy_flat, dir_holder);
        write_record(target_fd, key, owner_id, erased, [] { return false; });
        record.voice.speaker.reset();
        record.voice.recipe.clear();
        record.generation = next_gen;
        bucket.generation = next_gen;
        try {
            write_generation(target_fd, bucket.generation);
        } catch (...) {
            // Tombstone and generation are durably persisted in <key>.json.
        }
        return true;
    }
    return false;
}

} // namespace holos
