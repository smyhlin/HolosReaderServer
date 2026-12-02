#pragma once

#include "holos/runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

inline constexpr std::string_view default_single_owner_id = "deployment-owner-v1";
inline constexpr std::size_t default_owner_max_private_voices = 8;
inline constexpr std::size_t default_owner_max_active_jobs = 4;

enum class OwnerRole {
    owner,
    operator_role,
};

struct OwnerQuota {
    std::size_t max_private_voices = default_owner_max_private_voices;
    std::size_t max_active_jobs = default_owner_max_active_jobs;
};

struct OwnerIdentity {
    std::string id;
    std::string display_name;
    OwnerRole role = OwnerRole::owner;
    OwnerQuota quota{};
};

bool valid_owner_id(std::string_view id) noexcept;
bool valid_bearer_token(std::string_view token) noexcept;
bool valid_store_key(std::string_view key) noexcept;

// Redacts Bearer/Basic authorization strings and any supplied literal secrets.
std::string redact_secrets(std::string_view input, const std::vector<std::string>& extra_secrets = {});

// Thread-safe authentication and credential registry supporting both the default
// single-operator token deployment and opt-in multi-owner deployments.
class OwnerRegistry {
public:
    OwnerRegistry();
    ~OwnerRegistry();
    OwnerRegistry(const OwnerRegistry&) = delete;
    OwnerRegistry& operator=(const OwnerRegistry&) = delete;
    OwnerRegistry(OwnerRegistry&&) noexcept;
    OwnerRegistry& operator=(OwnerRegistry&&) noexcept;

    // Default single-operator mode: one bearer token owns default_single_owner_id with operator privileges.
    static std::shared_ptr<OwnerRegistry> single_owner(
        std::string_view token,
        std::string_view owner_id = default_single_owner_id);

    // Opt-in multi-owner mode loaded from a JSON configuration file (supports live reload on change).
    static std::shared_ptr<OwnerRegistry> from_file(const std::filesystem::path& path);

    // Opt-in multi-owner mode parsed from JSON text.
    static std::shared_ptr<OwnerRegistry> from_json(std::string_view json_text);

    bool multi_owner() const noexcept;
    std::size_t owner_count() const;

    // Constant-time authentication against all active owner tokens.
    std::optional<OwnerIdentity> authenticate_bearer(std::string_view authorization_header) const;
    std::optional<OwnerIdentity> authenticate_basic_password(std::string_view password) const;

    // Live file-backed reload for credential rotation/revocation without restart.
    // Returns true if the file changed and was atomically reloaded.
    bool reload_if_changed();

    // Programmatic credential rotation/revocation (also used in tests).
    bool rotate_owner_tokens(std::string_view owner_id, std::vector<std::string> new_tokens);
    bool add_owner_token(std::string_view owner_id, std::string new_token);
    bool revoke_owner_token(std::string_view owner_id, std::string_view token);
    bool revoke_owner(std::string_view owner_id);

    // Returns a redacted copy of input with all currently configured tokens scrubbed.
    std::string redact(std::string_view input) const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Reusable owner-scoped filesystem store contract for C11 (voices), C12 (sync), and C13 (export/search).
// Enforces 0700 directory permissions, 0600 file permissions, O_NOFOLLOW, atomic .pending -> .json publish,
// and per-owner monotonic generation tracking.
class OwnerScopedStore {
public:
    OwnerScopedStore(const std::filesystem::path& root, std::string_view owner_id, std::string_view domain = {});

    const std::string& owner_id() const noexcept { return owner_id_; }
    const std::string& domain() const noexcept { return domain_; }
    const std::filesystem::path& directory() const noexcept { return dir_; }

    std::optional<std::string> read_blob(std::string_view key) const;
    void write_blob_atomic(std::string_view key, std::string_view content) const;
    bool remove_blob(std::string_view key) const;
    std::vector<std::string> list_keys() const;

    std::uint64_t generation() const;
    std::uint64_t bump_generation() const;

private:
    std::string owner_id_;
    std::string domain_;
    std::filesystem::path dir_;
};

class OwnerStoreRoot {
public:
    explicit OwnerStoreRoot(const std::filesystem::path& root);
    const std::filesystem::path& root() const noexcept { return root_; }
    OwnerScopedStore for_owner(const OwnerIdentity& owner, std::string_view domain = {}) const;
    OwnerScopedStore for_owner_id(std::string_view owner_id, std::string_view domain = {}) const;

private:
    std::filesystem::path root_;
};

struct MigrationReport {
    std::string target_owner_id;
    std::size_t migrated_records = 0;
    std::size_t skipped_already_migrated = 0;
};

// Migrates legacy flat single-owner voice records (<dir>/<32-hex>.json) into
// <dir>/owners/<target_owner_id>/<32-hex>.json atomically and idempotently.
MigrationReport migrate_single_owner_voice_store(
    const std::filesystem::path& directory,
    std::string_view target_owner_id = default_single_owner_id);

} // namespace holos
