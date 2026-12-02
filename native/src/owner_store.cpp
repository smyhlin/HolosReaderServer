#include "holos/owner_store.hpp"

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <set>

namespace holos {
namespace {

using Json = nlohmann::json;
constexpr std::size_t auth_size = 7 + 256;
using AuthBuf = std::array<unsigned char, auth_size>;

struct FdGuard {
    explicit FdGuard(int fd) : fd(fd) {
        if (fd < 0) throw RuntimeError("owner_store_unavailable");
    }
    ~FdGuard() { ::close(fd); }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    const int fd;
};

bool is_hex_str(std::string_view s, std::size_t bytes) noexcept {
    return s.size() == bytes * 2 && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

AuthBuf make_bearer_buf(std::string_view token) {
    AuthBuf buf{};
    std::memcpy(buf.data(), "Bearer ", 7);
    std::memcpy(buf.data() + 7, token.data(), token.size());
    return buf;
}

void ensure_private_dir(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
            throw RuntimeError("owner_store_mkdir_failed");
        }
    }
    FdGuard fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (::fstat(fd.fd, &st) != 0 || st.st_uid != ::geteuid() || !S_ISDIR(st.st_mode) || (st.st_mode & 0077) != 0) {
        throw RuntimeError("owner_store_requires_private_permissions");
    }
}

void check_private_regular_file(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_uid != ::geteuid() || !S_ISREG(st.st_mode) || (st.st_mode & 0077) != 0) {
        throw RuntimeError("owner_store_requires_private_permissions");
    }
}

std::string read_all_fd(int fd, std::size_t max_bytes = 4 * 1024 * 1024) {
    std::string out;
    std::array<char, 8192> buf{};
    while (out.size() <= max_bytes) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw RuntimeError("owner_store_read_failed");
        if (n == 0) break;
        if (out.size() + static_cast<std::size_t>(n) > max_bytes) {
            throw RuntimeError("owner_store_record_too_large");
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return out;
}

void write_atomic_at(int dir_fd, const std::string& final_name, const std::string& temp_name, std::string_view content) {
    FdGuard file(::openat(dir_fd, temp_name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
    try {
        std::string_view remaining = content;
        while (!remaining.empty()) {
            const ssize_t n = ::write(file.fd, remaining.data(), remaining.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw RuntimeError("owner_store_write_failed");
            remaining.remove_prefix(static_cast<std::size_t>(n));
        }
        if (::fsync(file.fd) != 0) throw RuntimeError("owner_store_write_failed");
        if (::renameat(dir_fd, temp_name.c_str(), dir_fd, final_name.c_str()) != 0) {
            throw RuntimeError("owner_store_publish_failed");
        }
    } catch (...) {
        ::unlinkat(dir_fd, temp_name.c_str(), 0);
        throw;
    }
    ::fsync(dir_fd);
}

struct StoredOwner {
    OwnerIdentity identity;
    bool revoked = false;
    std::vector<std::string> raw_tokens;
    std::vector<AuthBuf> bearer_tokens;
};

std::vector<StoredOwner> parse_owners_json(std::string_view json_text) {
    Json root;
    try {
        root = Json::parse(json_text);
    } catch (...) {
        throw RuntimeError("invalid_owners_config");
    }
    if (!root.is_object() || !root.contains("version") || !root.at("version").is_number_integer() ||
        root.at("version").get<int>() != 1 || !root.contains("owners") || !root.at("owners").is_array() ||
        root.at("owners").empty()) {
        throw RuntimeError("invalid_owners_config");
    }
    std::vector<StoredOwner> result;
    std::set<std::string> seen_ids;
    std::set<std::string> seen_tokens;
    for (const auto& entry : root.at("owners")) {
        if (!entry.is_object() || !entry.contains("id") || !entry.at("id").is_string()) {
            throw RuntimeError("invalid_owner_entry");
        }
        StoredOwner item;
        item.identity.id = entry.at("id").get<std::string>();
        if (!valid_owner_id(item.identity.id)) throw RuntimeError("invalid_owner_id");
        if (!seen_ids.insert(item.identity.id).second) throw RuntimeError("duplicate_owner_id");

        if (entry.contains("displayName")) {
            if (!entry.at("displayName").is_string()) throw RuntimeError("invalid_owner_display_name");
            item.identity.display_name = entry.at("displayName").get<std::string>();
        }
        if (entry.contains("role")) {
            if (!entry.at("role").is_string()) throw RuntimeError("invalid_owner_role");
            const auto role = entry.at("role").get<std::string_view>();
            if (role == "owner") item.identity.role = OwnerRole::owner;
            else if (role == "operator") item.identity.role = OwnerRole::operator_role;
            else throw RuntimeError("invalid_owner_role");
        } else {
            item.identity.role = OwnerRole::owner;
        }
        if (entry.contains("revoked")) {
            if (!entry.at("revoked").is_boolean()) throw RuntimeError("invalid_owner_revoked");
            item.revoked = entry.at("revoked").get<bool>();
        }
        if (entry.contains("maxPrivateVoices")) {
            if (!entry.at("maxPrivateVoices").is_number_unsigned()) throw RuntimeError("invalid_owner_quota");
            const auto v = entry.at("maxPrivateVoices").get<std::size_t>();
            if (v == 0 || v > 64) throw RuntimeError("invalid_owner_quota");
            item.identity.quota.max_private_voices = v;
        }
        if (entry.contains("maxActiveJobs")) {
            if (!entry.at("maxActiveJobs").is_number_unsigned()) throw RuntimeError("invalid_owner_quota");
            const auto v = entry.at("maxActiveJobs").get<std::size_t>();
            if (v == 0 || v > 32) throw RuntimeError("invalid_owner_quota");
            item.identity.quota.max_active_jobs = v;
        }

        std::vector<std::string> tokens;
        if (entry.contains("token")) {
            if (!entry.at("token").is_string()) throw RuntimeError("invalid_owner_token");
            tokens.push_back(entry.at("token").get<std::string>());
        }
        if (entry.contains("tokens")) {
            if (!entry.at("tokens").is_array()) throw RuntimeError("invalid_owner_token");
            for (const auto& t : entry.at("tokens")) {
                if (!t.is_string()) throw RuntimeError("invalid_owner_token");
                tokens.push_back(t.get<std::string>());
            }
        }
        if (!item.revoked && tokens.empty()) {
            throw RuntimeError("owner_token_required");
        }
        for (auto& tok : tokens) {
            if (!valid_bearer_token(tok)) throw RuntimeError("invalid_owner_token");
            if (!seen_tokens.insert(tok).second) throw RuntimeError("duplicate_owner_token");
            item.bearer_tokens.push_back(make_bearer_buf(tok));
            item.raw_tokens.push_back(std::move(tok));
        }
        result.push_back(std::move(item));
    }
    return result;
}

std::string read_file_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw RuntimeError("owners_file_unreadable");
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad() || content.size() > 1024 * 1024) throw RuntimeError("owners_file_unreadable");
    return content;
}

} // namespace

bool valid_owner_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    if (id.front() == '.' || id.find("..") != std::string_view::npos) return false;
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyz0123456789._-";
    return id.find_first_not_of(allowed) == std::string_view::npos;
}

bool valid_bearer_token(std::string_view token) noexcept {
    if (token.size() < 32 || token.size() > 256) return false;
    return std::all_of(token.begin(), token.end(), [](unsigned char ch) { return ch >= 33 && ch <= 126; });
}

bool valid_store_key(std::string_view key) noexcept {
    if (key.empty() || key.size() > 128) return false;
    if (key.front() == '.' || key.find("..") != std::string_view::npos) return false;
    constexpr std::string_view allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-";
    return key.find_first_not_of(allowed) == std::string_view::npos;
}

std::string redact_secrets(std::string_view input, const std::vector<std::string>& extra_secrets) {
    std::string out(input);
    auto scrub_scheme = [&](std::string_view prefix) {
        std::size_t pos = 0;
        while (pos < out.size()) {
            // Case-insensitive search for prefix
            bool matched = false;
            if (pos + prefix.size() <= out.size()) {
                matched = true;
                for (std::size_t i = 0; i < prefix.size(); ++i) {
                    const char a = out[pos + i];
                    const char b = prefix[i];
                    const char la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a + ('a' - 'A')) : a;
                    const char lb = (b >= 'A' && b <= 'Z') ? static_cast<char>(b + ('a' - 'A')) : b;
                    if (la != lb) { matched = false; break; }
                }
            }
            if (!matched) {
                ++pos;
                continue;
            }
            const std::size_t val_start = pos + prefix.size();
            std::size_t val_end = val_start;
            while (val_end < out.size()) {
                const unsigned char c = static_cast<unsigned char>(out[val_end]);
                if (c <= 32 || c == '"' || c == '\'' || c == ',' || c == ';' || c == '}' || c == ')') break;
                ++val_end;
            }
            if (val_end > val_start) {
                out.replace(val_start, val_end - val_start, "[REDACTED]");
                pos = val_start + 10;
            } else {
                pos = val_start;
            }
        }
    };
    scrub_scheme("Bearer ");
    scrub_scheme("Basic ");
    for (const auto& secret : extra_secrets) {
        if (secret.empty()) continue;
        std::size_t pos = 0;
        while ((pos = out.find(secret, pos)) != std::string::npos) {
            out.replace(pos, secret.size(), "[REDACTED]");
            pos += 10;
        }
    }
    return out;
}

struct OwnerRegistry::State {
    mutable std::mutex mutex;
    bool is_multi_owner = false;
    std::filesystem::path source_file;
    std::uint64_t last_mtime_ns = 0;
    std::uint64_t last_ino = 0;
    std::uint64_t last_size = 0;
    std::vector<StoredOwner> owners;
};

OwnerRegistry::OwnerRegistry() : state_(std::make_unique<State>()) {}
OwnerRegistry::~OwnerRegistry() = default;
OwnerRegistry::OwnerRegistry(OwnerRegistry&&) noexcept = default;
OwnerRegistry& OwnerRegistry::operator=(OwnerRegistry&&) noexcept = default;

std::shared_ptr<OwnerRegistry> OwnerRegistry::single_owner(std::string_view token, std::string_view owner_id) {
    if (!valid_bearer_token(token)) {
        throw std::invalid_argument("bearer token must be 32–256 visible ASCII characters");
    }
    if (!valid_owner_id(owner_id)) {
        throw std::invalid_argument("invalid owner id");
    }
    auto reg = std::make_shared<OwnerRegistry>();
    reg->state_->is_multi_owner = false;
    StoredOwner owner;
    owner.identity.id = std::string(owner_id);
    owner.identity.role = OwnerRole::operator_role;
    owner.raw_tokens.emplace_back(token);
    owner.bearer_tokens.push_back(make_bearer_buf(token));
    reg->state_->owners.push_back(std::move(owner));
    return reg;
}

std::shared_ptr<OwnerRegistry> OwnerRegistry::from_json(std::string_view json_text) {
    auto parsed = parse_owners_json(json_text);
    auto reg = std::make_shared<OwnerRegistry>();
    reg->state_->is_multi_owner = true;
    reg->state_->owners = std::move(parsed);
    return reg;
}

std::shared_ptr<OwnerRegistry> OwnerRegistry::from_file(const std::filesystem::path& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        throw RuntimeError("owners_file_unreadable");
    }
    const auto text = read_file_text(path);
    auto parsed = parse_owners_json(text);
    auto reg = std::make_shared<OwnerRegistry>();
    reg->state_->is_multi_owner = true;
    reg->state_->source_file = path;
    reg->state_->last_mtime_ns = static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                                 static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
    reg->state_->last_ino = static_cast<std::uint64_t>(st.st_ino);
    reg->state_->last_size = static_cast<std::uint64_t>(st.st_size);
    reg->state_->owners = std::move(parsed);
    return reg;
}

bool OwnerRegistry::multi_owner() const noexcept {
    return state_->is_multi_owner;
}

std::size_t OwnerRegistry::owner_count() const {
    std::lock_guard lock(state_->mutex);
    return state_->owners.size();
}

std::optional<OwnerIdentity> OwnerRegistry::authenticate_bearer(std::string_view authorization_header) const {
    if (authorization_header.size() > auth_size ||
        authorization_header.find('\0') != std::string_view::npos ||
        !authorization_header.starts_with("Bearer ")) {
        return std::nullopt;
    }
    AuthBuf padded{};
    std::memcpy(padded.data(), authorization_header.data(), authorization_header.size());
    std::lock_guard lock(state_->mutex);
    std::optional<OwnerIdentity> matched;
    for (const auto& owner : state_->owners) {
        if (owner.revoked) continue;
        for (const auto& expected : owner.bearer_tokens) {
            if (CRYPTO_memcmp(padded.data(), expected.data(), padded.size()) == 0) {
                matched = owner.identity;
            }
        }
    }
    return matched;
}

std::optional<OwnerIdentity> OwnerRegistry::authenticate_basic_password(std::string_view password) const {
    if (password.empty() || 7 + password.size() > auth_size ||
        password.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    std::string bearer;
    bearer.reserve(7 + password.size());
    bearer.append("Bearer ");
    bearer.append(password);
    return authenticate_bearer(bearer);
}

bool OwnerRegistry::reload_if_changed() {
    std::lock_guard lock(state_->mutex);
    if (state_->source_file.empty()) return false;
    struct stat st{};
    if (::stat(state_->source_file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const auto mtime_ns = static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                          static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
    const auto ino = static_cast<std::uint64_t>(st.st_ino);
    const auto size = static_cast<std::uint64_t>(st.st_size);
    if (mtime_ns == state_->last_mtime_ns && ino == state_->last_ino && size == state_->last_size) {
        return false;
    }
    try {
        auto parsed = parse_owners_json(read_file_text(state_->source_file));
        state_->owners = std::move(parsed);
        state_->last_mtime_ns = mtime_ns;
        state_->last_ino = ino;
        state_->last_size = size;
        return true;
    } catch (...) {
        // Keep last known good registry on transient/invalid reload.
        return false;
    }
}

bool OwnerRegistry::rotate_owner_tokens(std::string_view owner_id, std::vector<std::string> new_tokens) {
    if (new_tokens.empty()) return false;
    for (const auto& t : new_tokens) {
        if (!valid_bearer_token(t)) return false;
    }
    std::lock_guard lock(state_->mutex);
    // Reject duplicates across other owners
    for (const auto& other : state_->owners) {
        if (other.identity.id == owner_id) continue;
        for (const auto& existing : other.raw_tokens) {
            if (std::find(new_tokens.begin(), new_tokens.end(), existing) != new_tokens.end()) {
                return false;
            }
        }
    }
    for (auto& owner : state_->owners) {
        if (owner.identity.id != owner_id) continue;
        std::vector<AuthBuf> bufs;
        bufs.reserve(new_tokens.size());
        for (const auto& t : new_tokens) bufs.push_back(make_bearer_buf(t));
        owner.raw_tokens = std::move(new_tokens);
        owner.bearer_tokens = std::move(bufs);
        owner.revoked = false;
        return true;
    }
    return false;
}

bool OwnerRegistry::add_owner_token(std::string_view owner_id, std::string new_token) {
    if (!valid_bearer_token(new_token)) return false;
    std::lock_guard lock(state_->mutex);
    for (const auto& other : state_->owners) {
        if (std::find(other.raw_tokens.begin(), other.raw_tokens.end(), new_token) != other.raw_tokens.end()) {
            return false;
        }
    }
    for (auto& owner : state_->owners) {
        if (owner.identity.id != owner_id) continue;
        owner.bearer_tokens.push_back(make_bearer_buf(new_token));
        owner.raw_tokens.push_back(std::move(new_token));
        owner.revoked = false;
        return true;
    }
    return false;
}

bool OwnerRegistry::revoke_owner_token(std::string_view owner_id, std::string_view token) {
    std::lock_guard lock(state_->mutex);
    for (auto& owner : state_->owners) {
        if (owner.identity.id != owner_id) continue;
        for (std::size_t i = 0; i < owner.raw_tokens.size(); ++i) {
            if (owner.raw_tokens[i] == token) {
                owner.raw_tokens.erase(owner.raw_tokens.begin() + static_cast<std::ptrdiff_t>(i));
                owner.bearer_tokens.erase(owner.bearer_tokens.begin() + static_cast<std::ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    }
    return false;
}

bool OwnerRegistry::revoke_owner(std::string_view owner_id) {
    std::lock_guard lock(state_->mutex);
    for (auto& owner : state_->owners) {
        if (owner.identity.id != owner_id) continue;
        owner.revoked = true;
        owner.raw_tokens.clear();
        owner.bearer_tokens.clear();
        return true;
    }
    return false;
}

std::string OwnerRegistry::redact(std::string_view input) const {
    std::vector<std::string> secrets;
    {
        std::lock_guard lock(state_->mutex);
        for (const auto& owner : state_->owners) {
            secrets.insert(secrets.end(), owner.raw_tokens.begin(), owner.raw_tokens.end());
        }
    }
    return redact_secrets(input, secrets);
}

OwnerScopedStore::OwnerScopedStore(const std::filesystem::path& root, std::string_view owner_id, std::string_view domain)
    : owner_id_(owner_id), domain_(domain) {
    if (!valid_owner_id(owner_id)) throw RuntimeError("invalid_owner_id");
    if (!domain.empty() && !valid_owner_id(domain)) throw RuntimeError("invalid_store_domain");
    ensure_private_dir(root);
    const auto owners_dir = root / "owners";
    ensure_private_dir(owners_dir);
    auto target = owners_dir / owner_id_;
    ensure_private_dir(target);
    if (!domain_.empty()) {
        target /= domain_;
        ensure_private_dir(target);
    }
    dir_ = std::move(target);
}

std::optional<std::string> OwnerScopedStore::read_blob(std::string_view key) const {
    if (!valid_store_key(key)) throw RuntimeError("invalid_store_key");
    FdGuard dir_fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const std::string name = std::string(key) + ".json";
    const int raw_fd = ::openat(dir_fd.fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (raw_fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw RuntimeError("owner_store_read_failed");
    }
    FdGuard file_fd(raw_fd);
    check_private_regular_file(file_fd.fd);
    return read_all_fd(file_fd.fd);
}

void OwnerScopedStore::write_blob_atomic(std::string_view key, std::string_view content) const {
    if (!valid_store_key(key)) throw RuntimeError("invalid_store_key");
    FdGuard dir_fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const std::string final_name = std::string(key) + ".json";
    const std::string temp_name = std::string(key) + ".pending";
    write_atomic_at(dir_fd.fd, final_name, temp_name, content);
}

bool OwnerScopedStore::remove_blob(std::string_view key) const {
    if (!valid_store_key(key)) throw RuntimeError("invalid_store_key");
    FdGuard dir_fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const std::string final_name = std::string(key) + ".json";
    if (::unlinkat(dir_fd.fd, final_name.c_str(), 0) != 0) {
        if (errno == ENOENT) return false;
        throw RuntimeError("owner_store_remove_failed");
    }
    ::fsync(dir_fd.fd);
    return true;
}

std::vector<std::string> OwnerScopedStore::list_keys() const {
    std::vector<std::string> keys;
    for (const auto& entry : std::filesystem::directory_iterator(dir_)) {
        if (!entry.is_regular_file()) continue;
        const auto name = entry.path().filename().string();
        if (name.starts_with('.') || !name.ends_with(".json")) continue;
        const auto stem = name.substr(0, name.size() - 5);
        if (valid_store_key(stem)) keys.push_back(stem);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

std::uint64_t OwnerScopedStore::generation() const {
    FdGuard dir_fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const int raw_fd = ::openat(dir_fd.fd, ".generation", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (raw_fd < 0) {
        if (errno == ENOENT) return 0;
        throw RuntimeError("owner_store_read_failed");
    }
    FdGuard file_fd(raw_fd);
    check_private_regular_file(file_fd.fd);
    const auto text = read_all_fd(file_fd.fd, 64);
    try {
        return std::stoull(text);
    } catch (...) {
        throw RuntimeError("owner_store_invalid_generation");
    }
}

std::uint64_t OwnerScopedStore::bump_generation() const {
    const auto next = generation() + 1;
    FdGuard dir_fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    write_atomic_at(dir_fd.fd, ".generation", ".generation.pending", std::to_string(next));
    return next;
}

OwnerStoreRoot::OwnerStoreRoot(const std::filesystem::path& root) : root_(root) {
    ensure_private_dir(root_);
}

OwnerScopedStore OwnerStoreRoot::for_owner(const OwnerIdentity& owner, std::string_view domain) const {
    return OwnerScopedStore(root_, owner.id, domain);
}

OwnerScopedStore OwnerStoreRoot::for_owner_id(std::string_view owner_id, std::string_view domain) const {
    return OwnerScopedStore(root_, owner_id, domain);
}

MigrationReport migrate_single_owner_voice_store(
    const std::filesystem::path& directory,
    std::string_view target_owner_id) {
    if (!valid_owner_id(target_owner_id)) throw RuntimeError("invalid_owner_id");
    ensure_private_dir(directory);
    const auto owners_dir = directory / "owners";
    ensure_private_dir(owners_dir);
    const auto target_dir = owners_dir / std::string(target_owner_id);
    ensure_private_dir(target_dir);

    FdGuard src_fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    FdGuard dst_fd(::open(target_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));

    MigrationReport report;
    report.target_owner_id = std::string(target_owner_id);

    std::vector<std::string> legacy_files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_regular_file()) continue;
        const auto name = entry.path().filename().string();
        if (name.size() == 37 && is_hex_str(std::string_view(name).substr(0, 32), 16) &&
            std::string_view(name).substr(32) == ".json") {
            legacy_files.push_back(name);
        }
    }
    std::sort(legacy_files.begin(), legacy_files.end());

    for (const auto& name : legacy_files) {
        const auto dst_path = target_dir / name;
        if (std::filesystem::exists(dst_path)) {
            ++report.skipped_already_migrated;
            continue;
        }
        FdGuard in_fd(::openat(src_fd.fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        check_private_regular_file(in_fd.fd);
        auto payload = Json::parse(read_all_fd(in_fd.fd, 65536));
        if (payload.at("version") != 1 || payload.at("owner") != default_single_owner_id) {
            throw RuntimeError("unsupported_voice_storage_record");
        }
        payload["owner"] = target_owner_id;
        const auto key = name.substr(0, 32);
        write_atomic_at(dst_fd.fd, name, key + ".pending", payload.dump());
        if (::unlinkat(src_fd.fd, name.c_str(), 0) != 0) {
            throw RuntimeError("voice_storage_migration_cleanup_failed");
        }
        ++report.migrated_records;
    }
    if (report.migrated_records > 0) {
        ::fsync(src_fd.fd);
        ::fsync(dst_fd.fd);
    }
    return report;
}

} // namespace holos
